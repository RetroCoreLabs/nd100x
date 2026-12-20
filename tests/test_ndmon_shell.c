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
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include "cpu_types.h"
#include "machine_types.h"
#include "machine_protos.h"
#include "nd100x_ndmon.h"
#include <ndmon/mon_terminal_state.h>
#include <ndmon/mon_config.h>
#include <ndmon/mon_session.h>
#include <ndmon/mon_mode.h>
#include <ndmon/mon_call_log.h>
#include <ndmon/mon_calling.h>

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

#define TEST_LOCAL_WORDS 0x00100000u /* 1 MW installed: test_segment_above_page_777 needs physical page 1000B */

/* Instruction words (ND-100 Reference Manual ND-06.014): MON n = 153000B + n, JMP P-relative =
 * 124000B + displacement, SAA = 170400B + n, SAT = 171000B + n. */
#define OP_MON(n) ((uint16_t)(0153000u | ((n) & 0377u)))
#define OP_JMP_REL(d) ((uint16_t)(0124000u | ((d) & 0377u)))
#define OP_SAA(n) ((uint16_t)(0170400u | ((n) & 0377u)))
#define OP_SAT(n) ((uint16_t)(0171000u | ((n) & 0377u)))

#define PROG 0100u /* where each program starts */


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

/* Device 2 away from the console is the console's window (nd-lang probe GTOT): without the shell's
 * way to other terminals the call stops by name, with it the byte goes nowhere. */
static void test_other_terminal(void)
{
    printf("2B of another terminal (ndmonlib mon_set_terminal_output)\n");
    const uint16_t own = mon_session()->terminal_no;
    mon_session()->terminal_no = 044;
    nd100x_ndmon_drop_other_terminals();
    case_2b("08 device 2 from 44B", 2, 0101, 'S', 0101, "");
    case_2b("09 the own terminal after it", 1, 0102, 'S', 0102, "B");
    mon_session()->terminal_no = own;
}

/* 52B mode 1: the bytes of the shell's prompt, and the parity bit of a byte read from the card. */
static void test_typed_byte(void)
{
    printf("Capital letters (52B bit 0) of a typed byte\n");
    nd100x_ndmon_set_input(NULL, NULL, NULL, NULL);
    CHECK(nd100x_ndmon_typed_byte('q') == 'q', "off: as typed");
    mon_set_terminal_mode(1, 1);
    CHECK(nd100x_ndmon_typed_byte('q') == 'Q', "on: a capital, 7 bits");
    CHECK(nd100x_ndmon_typed_byte('1') == '1' && nd100x_ndmon_typed_byte(033) == 033, "on: others as typed");
    CHECK(mon_terminal_in_byte(NULL, 'q') == 0321, "on, read by a program: Q with its even parity bit");
    mon_set_terminal_mode(1, 0);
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
/* ---- a 2-bank :PROG, loaded and started as the shell does it -------------------------- */

static void put_be16(FILE *f, uint16_t v)
{
    fputc((v >> 8) & 0xFF, f);
    fputc(v & 0xFF, f);
}

/*
 * A 2-bank :PROG in the real layout (NDInsight prog-fileformat.md 1 and 3.2): header words
 * start, restart, Bank 1 040..0106, Bank 2 040..041; Bank 1 words from 0x200, Bank 2 words
 * from 0x20200. Both banks have a word at virtual 040, 011111B in Bank 1 and 022222B in Bank 2,
 * so which bank a data reference reached shows in the value read.
 *
 * Bank 1 code at 0100 (ND-100 Reference Manual ND-06.014: SAX = 171400B + n, LDA = 044000B,
 * STA = 004000B, ,X = 002000B):
 *   0100 SAX 0       X = 0
 *   0101 LDA ,X 40   PTM 1 from the start: through the alternative table, Bank 2 -> A = 022222B
 *   0102 STA ,X 42   Bank 2 042 = 022222B
 *   0103 MON 33      AltPageTable: APT = 2, PTM left as it is (lane 2, probes P33A, P33B)
 *   0104 LDA ,X 40   through the alternative table, Bank 2 -> A = 022222B
 *   0105 STA ,X 41   Bank 2 041 = 022222B
 *   0106 MON 0       ExitFromProgram: the run stops here
 * A 2-bank :PROG starts with PTM 1: lane 2 (SINTRAN III VSX/500 L on nd100x, nd-lang probe PTMT,
 * docs/measurements/test-system-layout-2026-12-13.md, lane C round 4) read Bank 2 with LDA ,X
 * before MON 33B as after it.
 */
static const char *write_two_bank_prog(char *path, size_t path_sz)
{
    snprintf(path, path_sz, "%s", "/tmp/nd100x-2bank-XXXXXX");
    int fd = mkstemp(path);
    if (fd < 0)
    {
        return NULL;
    }
    FILE *f = fdopen(fd, "wb");
    const uint16_t hdr[6] = {0100, 0100, 040, 0106, 040, 041};
    for (int i = 0; i < 6; i++)
    {
        put_be16(f, hdr[i]);
    }
    long pos = 12;
    for (; pos < 0x200; pos++)
    {
        fputc(0, f);
    }
    for (uint16_t a = 040; a <= 0106; a++, pos += 2)
    {
        uint16_t w = 0;
        switch (a)
        {
        case 040: w = 011111u; break;
        case 0100: w = 0171400u; break;
        case 0101: w = 0046040u; break;
        case 0102: w = 0006042u; break;
        case 0103: w = OP_MON(033); break;
        case 0104: w = 0046040u; break;
        case 0105: w = 0006041u; break;
        case 0106: w = OP_MON(0); break;
        default: break;
        }
        put_be16(f, w);
    }
    for (; pos < 0x20200; pos++)
    {
        fputc(0, f);
    }
    put_be16(f, 022222u); /* Bank 2 040 */
    put_be16(f, 0);       /* Bank 2 041 */
    fclose(f);
    return path;
}

static void test_two_bank_prog(void)
{
    printf("2-bank :PROG: Bank 2 behind page table 2, MON 33B, data through the alternative table\n");
    char path[64];
    if (!write_two_bank_prog(path, sizeof path))
    {
        CHECK(false, "could not write the temporary :PROG");
        return;
    }
    for (uint32_t a = 0; a < 0x20000u; a++)
    {
        mms_write_physical_memory((int)a, 0, true);
    }

    CHECK(machine_program_load(BOOT_PROG, 0, path, false, 0, false) == 0 && g_start_addr == 0100,
          "machine_program_load: start 0100");
    CHECK(machine_prog_map_two_bank(path, 0x10000u, false) == 0, "Bank 2 mapped");
    unlink(path);

    /* What was loaded, and where. */
    CHECK(mms_read_physical_memory(040, true) == 011111, "Bank 1 040 at physical 040");
    CHECK(mms_read_physical_memory(0101, true) == 0046040, "Bank 1 code at physical 0101");
    CHECK(mms_read_physical_memory(0x10000 + 040, true) == 022222,
          "Bank 2 040 at physical 0x10000 + 040");
    /* The page tables and the PCR, as set before the program runs. */
    CHECK((g_reg->reg_PCR[CURR_LEVEL] >> 9 & 3u) == 1u, "PCR PT = 1 (UPITN)");
    CHECK((g_reg->reg_PCR[CURR_LEVEL] >> 7 & 3u) == 2u, "PCR APT = 2 (UPITA)");
    CHECK((g_reg->reg_PCR[CURR_LEVEL] & 3u) == 0u, "PCR ring 0: user programs run in ring 0");
    CHECK(STS_PAGING_ON_IS_SET, "paging on");
    CHECK(STS_PAGE_TABLE_MODE_IS_SET, "PTM 1 at the start of a 2-bank :PROG (lane 2, probe PTMT)");
    CHECK((mms_get_page_table_entry(1, 0, Four) & 0x1FFu) == 0u, "PIT 1 page 0 -> physical page 0");
    CHECK((mms_get_page_table_entry(1, 63, Four) & 0x1FFu) == 63u, "PIT 1 page 63 -> physical page 63");
    CHECK((mms_get_page_table_entry(2, 0, Four) & 0x1FFu) == 64u, "PIT 2 page 0 -> physical page 64");
    CHECK((mms_get_page_table_entry(2, 63, Four) & 0x1FFu) == 127u,
          "PIT 2 page 63 -> physical page 127");
    CHECK((mms_get_page_table_entry(2, 5, Four) >> 29) == 7u, "PIT 2 pages: read, write, fetch");

    (void)run_program();
    CHECK(cpu_get_run_mode() == CPU_SHUTDOWN && gPC == 0107, "stopped at the MON 0 at 0106");
    CHECK(gA == 022222, "after MON 33B, LDA ,X read Bank 2");
    CHECK(mms_read_physical_memory(0x10000 + 042, true) == 022222 && mms_read_physical_memory(042, true) == 0,
          "before MON 33B too, LDA ,X read and STA ,X wrote Bank 2 (PTM 1 from the start)");
    CHECK(mms_read_physical_memory(0x10000 + 041, true) == 022222,
          "after MON 33B, STA ,X wrote Bank 2");
    CHECK(mms_read_physical_memory(041, true) == 0, "Bank 1 041 untouched");
    CHECK(STS_PAGE_TABLE_MODE_IS_SET, "PTM still 1 after MON 33B (set at the start, not changed by the call)");

    /* MON 34B: APT back to PT. */
    g_instr_funcs[OP_MON(034)](OP_MON(034));
    CHECK((g_reg->reg_PCR[CURR_LEVEL] >> 7 & 3u) == 1u, "MON 34B: APT = PT = 1");

    /* The next RUN-PROGRAM resets the CPU with cpu_reset() (nd100x_shell.c cmd_run_program),
     * the real reset, as here: paging off, PCR 0, PTM 0, page tables new and empty. */
    cpu_reset();
    CHECK(!STS_PAGING_ON_IS_SET, "after the reset: paging off");
    CHECK(!STS_PAGE_TABLE_MODE_IS_SET, "after the reset: PTM 0");
    CHECK(g_reg->reg_PCR[CURR_LEVEL] == 0, "after the reset: PCR 0");
    CHECK(mms_get_page_table_entry(2, 0, Four) == 0u, "after the reset: PIT 2 page 0 empty");

    CHECK(mms_read_physical_memory(040, true) == 0 && mms_read_physical_memory(0x10000 + 040, true) == 0,
          "after the reset: memory cleared, as at a fresh start (the shell loads the program after it)");

    /* A 1-bank program after it, loaded as the shell would: its data 033333B at virtual 040 is
     * read from physical 040, with paging off; Bank 2 of the old program gets 022222B again so a
     * read through the old alternative table would show.
     *   0040 033333 / 0100 SAX 0 / 0101 LDA ,X 40 / 0102 MON 0 */
    put(040, 033333u);
    mms_write_physical_memory(0x10000 + 040, 022222u, true);
    put(PROG, 0171400u);
    put(PROG + 1, 0046040u);
    put(PROG + 2, OP_MON(0));
    gA = 0;
    (void)run_program();
    CHECK(cpu_get_run_mode() == CPU_SHUTDOWN && gPC == PROG + 3, "1-bank program: stopped at its MON 0");
    CHECK(gA == 033333, "1-bank program after the 2-bank one: LDA ,X 40 read physical 040");
}

/*
 * A 1-bank :PROG whose last page (177400B..177777B) holds program words, started at 177777B,
 * the way MAC-1415C:PROG and FMAC-1408D:PROG start (header start 177777B; words 177776B and
 * 177777B are 173415B and 125377B in MAC-1415C). 125377B is JMP I *-1 (nd100-dis: P-relative,
 * indirect, displacement -1), so the start jumps to the address held in 177776B; B plays no
 * part. Under SINTRAN III VSX/500 L (lane 2) MAC-1415C runs, so the word at 177777B is the
 * program's word there.
 *
 * The loader runs right after cpu_reset(), with paging off. A CPU write to 177400B..177777B
 * with paging off goes to the page-table shadow memory (cpu_mms.c, mms_is_address_shadow_memory),
 * so the last page of the program never reached memory, and the start fetched 0 (STZ) from
 * there. SINTRAN brings a program in from the disc by DMA, which writes memory and never the
 * shadow memory (device.c dev_dma_write).
 *   0100 SAA 7      A = 7
 *   0101 MON 0      the run stops here
 *   177776 000100   the address the start jumps through
 *   177777 125377   JMP I *-1
 */
static void test_prog_last_page(void)
{
    printf("1-bank :PROG with its start in the last page (177777B), loaded after a reset\n");
    char path[64];
    snprintf(path, sizeof path, "%s", "/tmp/nd100x-lastpage-XXXXXX");
    int fd = mkstemp(path);
    if (fd < 0)
    {
        CHECK(false, "could not write the temporary :PROG");
        return;
    }
    FILE *f = fdopen(fd, "wb");
    const uint16_t hdr[6] = {0177777u, 0177777u, 0100u, 0177777u, 0177777u, 0};
    for (int i = 0; i < 6; i++)
    {
        put_be16(f, hdr[i]);
    }
    for (long pos = 12; pos < 0x200; pos++)
    {
        fputc(0, f);
    }
    for (uint32_t a = 0100; a <= 0177777u; a++)
    {
        uint16_t w = 0;
        switch (a)
        {
        case 0100: w = OP_SAA(7); break;
        case 0101: w = OP_MON(0); break;
        case 0177400: w = 054321u; break; /* first word of the shadow range */
        case 0177776: w = 0100u; break;
        case 0177777: w = 0125377u; break;
        default: break;
        }
        put_be16(f, w);
    }
    fclose(f);

    cpu_reset(); /* as RUN-PROGRAM does before it loads (nd100x_shell.c run_program_file) */
    CHECK(machine_program_load(BOOT_PROG, 0, path, false, 0, false) == 0 && g_start_addr == 0177777,
          "machine_program_load: start 177777B");
    CHECK(machine_prog_map_two_bank(path, 0x10000u, false) == 0, "page tables 1 and 2");
    unlink(path);

    /* Not privileged, with paging on and ring 0: memory, not the shadow memory. */
    CHECK(mms_read_physical_memory(0177777, false) == 0125377 &&
              mms_read_physical_memory(0177400, false) == 054321,
          "the last page is in memory: physical 177777B = 125377B, 177400B = 054321B");
    CHECK((mms_get_page_table_entry(1, 63, Four) & 0x1FFu) == 63u,
          "page table 1 page 63 -> physical page 63, not overwritten by program words");

    gA = 0;
    gPC = 0177777;
    cpu_set_run_mode(CPU_RUNNING);
    for (int i = 0; i < 20 && cpu_get_run_mode() != CPU_SHUTDOWN; i++)
    {
        (void)cpu_run(1);
    }
    printf("  stopped: P %06o A %06o\n", (unsigned)gPC, (unsigned)gA);
    CHECK(cpu_get_run_mode() == CPU_SHUTDOWN && gPC == 0102 && gA == 7,
          "JMP I *-1 at 177777B went through 177776B to 0100: stopped at 0102 with A 7");
}

/* MON 323B's swap copy and its "back to the program" (ndmonlib nd100_swap_write and nd100_page_back)
 * must work on the memory words of the program's page, as SINTRAN's swap copy (written to the disc by
 * DMA) does. Physical words 177400B-177777B are also the page-table shadow memory, which only the CPU
 * sees; the swap copy used to read them as the CPU (privileged), got the page-table words, and the
 * page_back wrote those into memory. Found with (NOTIS)WP-MAIN-N09: the link block at 177373B lost
 * its segment name WPION after 323B "back" and the program printed NO SUCH SEGMENT NAME (nd-lang
 * core round 39). Run after test_prog_last_page: page table 1 page 63 -> physical page 63, and memory
 * word 177400B = 054321B. MON 377B is given a host entry that does the two steps. */
static int s_swap_rc = -1, s_back_rc = -1;
static MonResult swap_then_back(MonContext *ctx, MonNd100 *cpu)
{
    char why[160];
    s_swap_rc = ctx->nd100_swap_write(ctx->cpu, why, sizeof why);
    /* the program's page is overwritten while a segment is over it */
    mms_dma_write_physical_memory(0177400, 0);
    s_back_rc = ctx->nd100_page_back(ctx->cpu, 1u, 63u, why, sizeof why);
    cpu->skip = 1;
    return MON_SUCCESS;
}

static void test_swap_copy_last_page(void)
{
    printf("323B swap copy and back: the last 400B words of the program's page 77B\n");
    CHECK(mon_nd100_set_host_call(0377u, swap_then_back) == 0, "MON 377B host entry taken");
    CHECK(mms_read_physical_memory(0177400, true) != 054321,
          "the CPU's privileged read of 177400B is the shadow memory, not the memory word");
    uint16_t at = put_call_tail(PROG, 0377u);
    (void)run_program();
    CHECK(returned_where(at) == 'S', "MON 377B ran");
    CHECK(s_swap_rc == 0 && s_back_rc == 0, "swap copy written, page given back");
    CHECK(mms_read_physical_memory(0177400, false) == 054321,
          "177400B is the program's word 054321B again after the page came back");
    (void)mon_nd100_set_host_call(0377u, NULL);
}

/* A reentrant segment's page above physical page 777B (MON 323B, ndmonlib nd100_segment_in_memory and
 * nd100_pit_write). The run puts reentrant segments in physical memory from page 200B on, one after the
 * other, so the fifth NOTIS-WP segment of (NOTIS)WP-PRINT run as the subsystem WP-PRINT (WPEDITN, 58 pages
 * from page 713B) reaches page 1000B. A page-table entry in the 16-bit form of normal addressing holds
 * physical pages 0-777B only (convert_to_16_bit_pte keeps 9 bits), so page 1000B became page 0: the
 * program read zero words at 152000B-163777B, jumped through 115640B into them and started again from 0
 * (sintranx r18, nd-lang core round 40). SINTRAN III L runs with extended addressing (SEX, 150406B, in
 * the resident at 030501B, 033100B and 042656B; no REX in the resident; NDInsight
 * tools/sintran-segment-carver/versions/L-VSX-500/resident/SINTRAN-DATA_commoncode.dis), where an entry
 * is two words with a 14-bit physical page (ND-100 Functional Description ND-06.015.02 section 3.3).
 * The run sets it with the page tables (machine_prog_map_two_bank).
 *   0100 LDA ,X 3     X = 012000B: page table 1 entry 5
 *   0101 MON 0 */
static int s_seg_rc = -1;
static uint32_t s_seg_phys = 0;
static MonResult segment_far_up(MonContext *ctx, MonNd100 *cpu)
{
    char why[160];
    const unsigned pages = 0601u; /* pages 200B-1000B */
    uint16_t *words = calloc((size_t)pages * 1024u, sizeof *words);
    if (words == NULL)
    {
        cpu->skip = 1;
        return MON_SUCCESS;
    }
    words[0600u * 1024u + 3u] = 012345u; /* segment page 600B, word 3: physical page 1000B */
    s_seg_rc = ctx->nd100_segment_in_memory(ctx->cpu, 0377u, words, pages, &s_seg_phys, why, sizeof why);
    free(words);
    if (s_seg_rc == 0)
    {
        /* RPM and FPM, as overlay() enters a segment page (SGSTA 160000B AND 073777B) */
        ctx->nd100_pit_write(ctx->cpu, 1u, 5u, 060000u, s_seg_phys + 0600u);
    }
    cpu->skip = 1;
    return MON_SUCCESS;
}

static void test_segment_above_page_777(void)
{
    printf("323B: a reentrant segment page at physical page 1000B, read through page table 1\n");
    CHECK(machine_prog_map_two_bank(NULL, 0x10000u, false) == 0, "page tables 1 and 2");
    CHECK(mon_nd100_set_host_call(0377u, segment_far_up) == 0, "MON 377B host entry taken");
    uint16_t at = put_call_tail(PROG, 0377u);
    (void)run_program();
    CHECK(returned_where(at) == 'S', "MON 377B ran");
    CHECK(s_seg_rc == 0 && s_seg_phys == 0200u, "the segment is in memory from physical page 200B");
    CHECK((mms_get_page_table_entry(1, 5, Four) & 0x3FFFu) == 01000u,
          "page table 1 entry 5 holds physical page 1000B");
    put(PROG, 0046003u); /* LDA ,X 3 */
    put(PROG + 1, OP_MON(0));
    gX = 012000u;
    gA = 0;
    (void)run_program();
    printf("  LDA ,X 3 with X 012000B: A %06o\n", (unsigned)gA);
    CHECK(cpu_get_run_mode() == CPU_SHUTDOWN && gA == 012345u,
          "LDA read the segment's word 012345B at physical page 1000B, not page 0");
    (void)mon_nd100_set_host_call(0377u, NULL);
}

/* SET-TERMINAL-TYPE in the shell, then MON 16B from an ND-100 program gives that type:
 *   0100 SAT 1     T = 1, the own terminal
 *   0101 MON 16    GetTerminalType: skip return, the type in A
 *   then the N/S tail (put_call_tail). */
static char *no_answer(const char *prompt, bool secret)
{
    (void)prompt;
    (void)secret;
    return NULL;
}

/* line: the whole SET-TERMINAL-TYPE line; type: what 16B must give after it. SET-TERMINAL-TYPE,,N
 * and SET-TERMINAL-TYPE ,N set the own terminal, SET-TERMINAL-TYPE ,,N sets 0 (lane 2, nd-lang
 * docs/measurements/set-terminal-type-forms-2026-12-09.md; ndmonlib BUGS M101). */
static void case_16b_after_set(const char *line, const char *type)
{
    nd100x_ndmon_set_terminal_type(line, no_answer);
    put(PROG, OP_SAT(1));
    uint16_t mon_at = put_call_tail(PROG + 1, 016);
    gA = 0;
    (void)run_program();
    char got = returned_where(mon_at);
    printf("  16B after %s: %c A=%06o\n", line, got, gA);
    CHECK(got == 'S', "16B: skip return");
    CHECK(gA == (uint16_t)strtol(type, NULL, 10),
          "16B: A is the type set");
}

static void test_16b_terminal_type(void)
{
    printf("16B GetTerminalType after the shell's SET-TERMINAL-TYPE\n");
    case_16b_after_set("SET-TERMINAL-TYPE,,6", "6");
    case_16b_after_set("SET-TERMINAL-TYPE ,93", "93");
    case_16b_after_set("SET-TERMINAL-TYPE,,103", "103");
    /* SET-TERMINAL-TYPE ,,103 sets 0, which 16B does not give back as it is: a 0 read takes the start-up
     * default (ndmonlib mon_16B); the 0 itself is checked in ndmonlib's test command_line. */
}

/* 312B and 262B on the CPU loop, as SINTRAN III answered nd-lang probe MONP7:
 *   A = n, 0100 MON 312, then the N/S tail: skip with MCTAB[n] in A, or P+1 with 0;
 *   X = 200B, 0100 SAA n, 0101 MON 262, the tail: A 0 skips and the 12 words are at X.
 * A and X are set by the test, not by SAA / SAX: those take 8 bits, sign-extended. */
static void test_312b_262b(void)
{
    printf("312B CheckMonCall and 262B GetSystemInfo on the CPU loop (MONP7)\n");
    static const uint16_t num[3] = {0312, 0310, 0};
    static const uint16_t ent[3] = {032600, 0, 032673};
    for (int k = 0; k < 3; k++)
    {
        uint16_t mon_at = put_call_tail(PROG, 0312);
        gA = num[k];
        (void)run_program();
        char got = returned_where(mon_at);
        CHECK(got == (ent[k] ? 'S' : 'N') && gA == ent[k],
              ent[k] ? "312B: skip, the MCTAB entry in A (MONP7 04, 06)" : "312B: P+1, 0 in A (MONP7 05)");
    }

    static const uint16_t words[12] = {0144, 01002, 0, 0156, 02514, 0, 0, 042, 011, 020, 014, 03704};
    for (int i = 0; i < 12; i++)
    {
        put((uint16_t)(0200 + i), 0123456);
    }
    put(PROG, OP_SAA(1));
    uint16_t mon_at = put_call_tail(PROG + 1, 0262);
    gX = 0200;
    (void)run_program();
    CHECK(returned_where(mon_at) == 'N' && gA == 0174 && mms_read_physical_memory(0200, true) == 0123456,
          "262B A 1: P+1, 174B in A, the buffer not written (MONP7 01)");
    put(PROG, OP_SAA(0));
    gX = 0200;
    (void)run_program();
    int same = 1;
    for (int i = 0; i < 12; i++)
    {
        same &= (mms_read_physical_memory(0200 + i, true) == words[i]);
    }
    CHECK(returned_where(mon_at) == 'S' && gA == 0 && same,
          "262B A 0: skip, the 12 words SINTRAN III gave at X (MONP7 03)");
}

static void test_normal_mode_traps_to_level_14(void)
{
    printf("Normal execution: MON goes to level 14 (SINTRAN), never to ndmonlib\n");
    nd100x_ndmon_disable();
    memset(g_reg, 0, sizeof(*g_reg));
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

/* ---- the terminal input of 1B: a byte that comes after some tries, or never -------------- */
static int s_in_byte = -1;   /* the byte the terminal card will hold, -1 none */
static int s_in_tries = 0;   /* tries that find nothing before the byte is there (its line time) */
static bool s_in_ended = false;
static int s_in_polls = 0;
static bool fake_char_available(void *ctx)
{
    (void)ctx;
    s_in_polls++;
    if (s_in_tries > 0)
    {
        s_in_tries--;
        return false;
    }
    return s_in_byte >= 0;
}
static int fake_read_char(void *ctx)
{
    int b = fake_char_available(ctx) ? s_in_byte : -1;
    s_in_byte = -1;
    return b;
}
static bool fake_input_ended(void *ctx)
{
    (void)ctx;
    return s_in_ended;
}

/* 1B InByte, T = 1 (manual p.319 MAC example: the byte in A on the skip return). Nothing typed
 * yet: the program waits at the call - the MON is made again until the byte is there. Nothing
 * typed and no byte can come (stdin ended, no telnet): the run stops by name at the MON. */
static void test_1b_terminal_input(void)
{
    printf("1B InByte from the terminal in shell mode\n");
    nd100x_ndmon_set_input(fake_read_char, fake_char_available, fake_input_ended, NULL);

    put(PROG, OP_SAT(1));
    put(PROG + 1, OP_SAA(0));
    uint16_t mon_at = put_call_tail(PROG + 2, 1);
    s_in_byte = 0321; /* 'Q' with its even-parity bit, as SINTRAN III gave it (NDInsight 1B YAML) */
    s_in_tries = 5;
    s_in_ended = false;
    s_in_polls = 0;
    (void)run_program();
    char got = returned_where(mon_at);
    printf("  byte after 5 empty tries: %c A=%06o polls=%d\n", got, gA, s_in_polls);
    CHECK(got == 'S' && gA == 0321, "1B: the byte that came in A, skip return");
    CHECK(s_in_polls >= 6, "1B: the call was made again while nothing was typed");

    s_in_byte = -1;
    s_in_tries = 0;
    s_in_ended = false;
    (void)run_program();
    printf("  nothing typed, input may come: run mode %d P=%06o A=%06o\n", (int)cpu_get_run_mode(), gPC, gA);
    CHECK(cpu_get_run_mode() != CPU_SHUTDOWN && gPC == mon_at && gA == 0,
          "1B: nothing typed - still waiting at the MON, A as loaded");

    s_in_ended = true;
    (void)run_program();
    printf("  nothing typed, input ended: run mode %d P=%06o A=%06o\n", (int)cpu_get_run_mode(), gPC, gA);
    CHECK(cpu_get_run_mode() == CPU_SHUTDOWN && gPC == (uint16_t)(mon_at + 1) && gA == 0,
          "1B: input ended - the run stops at the MON by name, A as loaded");

    nd100x_ndmon_set_input(NULL, NULL, NULL, NULL);
}

/* ---- the terminal input of 310B: a line whose bytes come one at a time --------------------- */
static const char *s_line = "";
static size_t s_line_pos = 0;  /* bytes taken by the program */
static size_t s_line_have = 0; /* bytes typed so far */
static bool line_char_available(void *ctx)
{
    (void)ctx;
    return s_line_pos < s_line_have;
}
static int line_read_char(void *ctx)
{
    (void)ctx;
    return s_line_pos < s_line_have ? (unsigned char)s_line[s_line_pos++] : -1;
}
static size_t line_peek(void *ctx, uint8_t *out, size_t max)
{
    (void)ctx;
    size_t n = s_line_have - s_line_pos;
    for (size_t i = 0; i < n && i < max; i++)
    {
        out[i] = (uint8_t)s_line[s_line_pos + i];
    }
    return n;
}
static bool line_input_ended(void *ctx)
{
    (void)ctx;
    return false;
}

/* 1B T 0 after RUN-PROGRAM with words after the name, as SINTRAN III gave it (nd-lang probe
 * MONPN on lane 2): the space, the text, CR, each with even parity. After the command line the
 * next 1B T 0 reads a new line with MONED, the @ prompt's line editor (ndmonlib c6f205f,
 * mon_1B_InByte.c moned_read_line; MON trace of COS-CONN-TO-E02 on lane 2, nd-lang
 * docs/measurements/cosmos-ct-echo-xfm2p-lane2-2026-12-09.md section 6): the line typed on the
 * terminal comes back from its first byte, upper case, even parity, ended by CR. */
static void test_1b_device0_command_line(void)
{
    printf("1B InByte device 0 after RUN-PROGRAM <name> C\n");
    char w[] = "C";
    char *argv[] = {w};
    nd100x_ndmon_set_command_line(1, argv);
    nd100x_ndmon_set_input(line_read_char, line_char_available, line_input_ended, line_peek);
    s_line = "q\r"; /* typed on the terminal after the command line */
    s_line_pos = 0;
    s_line_have = 2;
    static const uint16_t want[] = {0240, 0303, 0215, 0321, 0215};
    for (int k = 0; k < 5; k++)
    {
        put(PROG, OP_SAT(0));
        put(PROG + 1, OP_SAA(0));
        uint16_t mon_at = put_call_tail(PROG + 2, 1);
        (void)run_program();
        char got = returned_where(mon_at);
        printf("  read %d: %c A=%06o\n", k, got, gA);
        CHECK(got == 'S' && gA == want[k], "1B T 0: space, C, CR with parity, then the next line read by MONED");
    }
    mon_terminal_state_reset();
    nd100x_ndmon_set_input(NULL, NULL, NULL, NULL);
}

/* 310B In8AndFlag, T = 1, after 4B break strategy 1 (COB-GEN-C00 reads its input file name this
 * way). The terminal card gives the typed bytes one at a time, so with A B typed the call waits
 * at the MON, and with A B C RETURN typed it reads them in one call, as SINTRAN III gave it
 * (nd-lang probe MONQZ: A D = A B C RETURN with parity, T 100004B), each byte echoed. Before the
 * look-ahead the call read A and B and stopped the run ("the input ended after 2 bytes"). */
static void test_310b_waits_for_line(void)
{
    printf("310B In8AndFlag waits until the line is typed\n");
    nd100x_ndmon_set_input(line_read_char, line_char_available, line_input_ended, line_peek);
    mon_set_break_strategy(1u, 1, NULL, 0u);

    put(PROG, OP_SAT(1));
    put(PROG + 1, OP_SAA(0));
    uint16_t mon_at = put_call_tail(PROG + 2, 0310);
    s_line = "ABC\r";
    s_line_pos = 0;
    s_line_have = 2;
    (void)run_program();
    printf("  A B typed: run mode %d P=%06o taken=%zu\n", (int)cpu_get_run_mode(), gPC, s_line_pos);
    CHECK(cpu_get_run_mode() != CPU_SHUTDOWN && gPC == mon_at && s_line_pos == 0,
          "310B: A B typed - waits at the MON, nothing taken");

    s_line_have = 4;
    (void)run_program();
    char got = returned_where(mon_at);
    printf("  A B C RETURN typed: %c A=%06o D=%06o T=%06o echo=%zu\n", got, gA, gD, gT, s_out_len);
    CHECK(got == 'S' && gA == 0040502 && gD == 0141615 && gT == 0100004,
          "310B: one call, A D T as SINTRAN III gave (MONQZ)");
    CHECK(s_out_len == 4, "310B: the four bytes echoed");

    mon_terminal_state_reset();
    nd100x_ndmon_set_input(NULL, NULL, NULL, NULL);
}

/* SHELL-PARITY COPY-IN, CHECK and COPY-OUT through nd100x_ndmon_parity and ndmonlib's
 * mon_parity.c: "CAB" CR LF goes into (TEST)CAB:SYMB as C3 41 42 8D 0A and comes back as it was. */
static void test_shell_parity(void)
{
    printf("TEST: SHELL-PARITY copy-in and copy-out under a temporary SINTRAN root\n");
    char root[] = "/tmp/nd100x-parity-XXXXXX";
    if (!mkdtemp(root))
    {
        CHECK(false, "SHELL-PARITY: temporary folder");
        return;
    }
    char dir[128], pc[128], back[128], host[128];
    snprintf(dir, sizeof dir, "%s/TEST", root);
    snprintf(pc, sizeof pc, "%s/pc.txt", root);
    snprintf(back, sizeof back, "%s/back.txt", root);
    snprintf(host, sizeof host, "%s/TEST/CAB.SYMB", root);
    mkdir(dir, 0755);
    FILE *f = fopen(pc, "wb");
    if (f)
    {
        fputs("CAB\r\n", f);
        fclose(f);
    }
    char old_root[1024];
    snprintf(old_root, sizeof old_root, "%s", mon_config_get_sintran_root());
    mon_config_set_sintran_root(root);
    char *in[] = {"SHELL-PARITY", "COPY-IN", pc, "(TEST)CAB:SYMB"};
    nd100x_ndmon_parity(4, in);
    unsigned char got[16];
    size_t n = 0;
    f = fopen(host, "rb");
    if (f)
    {
        n = fread(got, 1, sizeof got, f);
        fclose(f);
    }
    const unsigned char want[] = {0xC3, 0x41, 0x42, 0x8D, 0x0A};
    CHECK(n == 5 && memcmp(got, want, 5) == 0, "SHELL-PARITY COPY-IN: C3 41 42 8D 0A");
    char *out[] = {"SHELL-PARITY", "COPY-OUT", "(TEST)CAB:SYMB", back};
    nd100x_ndmon_parity(4, out);
    n = 0;
    f = fopen(back, "rb");
    if (f)
    {
        n = fread(got, 1, sizeof got, f);
        fclose(f);
    }
    CHECK(n == 5 && memcmp(got, "CAB\r\n", 5) == 0, "SHELL-PARITY COPY-OUT: the PC text back");
    mon_config_set_sintran_root(old_root);
    unlink(host);
    unlink(pc);
    unlink(back);
    rmdir(dir);
    rmdir(root);
}

/* The test's own folder: the SINTRAN root is the working directory, and ndmonlib makes SCRATCH in it. */
static char s_dir[] = "/tmp/nd100x-ndmon-XXXXXX";

static void remove_dir(void)
{
    char cmd[100];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", s_dir);
    if (chdir("/") != 0 || system(cmd) != 0)
    {
        fprintf(stderr, "could not remove %s\n", s_dir);
    }
}

/* None of the shell's own commands (nd100x_shell.c own_commands) hides behind SINTRAN III's. */
static void test_own_commands(void)
{
    static const char *const own[] = {
        "RUN-PROGRAM", "SHOW-REGISTERS", "RADIX",               "SHELL-DUMPS",
        "SHELL-DUMP",  "SHELL-PARITY",   "SHELL-TERMINAL-TYPES", "EXIT",
    };
    const size_t clash = nd100x_ndmon_own_clash(own, sizeof own / sizeof own[0]);
    CHECK(clash == 0, "no own command is, or fits, a SINTRAN III command");
}

/* The stop notice in lines of 80 columns at most (nd100x_stop_wrap): a 321B reason of 104 characters
 * was cut off at the edge of an 80-column console. */
static char s_wrap[8][96];
static int s_wrap_n;
static void wrap_line(void *arg, const char *s)
{
    (void)arg;
    if (s_wrap_n < 8)
    {
        (void)snprintf(s_wrap[s_wrap_n++], sizeof s_wrap[0], "%s", s);
    }
}

static void test_stop_wrap(void)
{
    static const char why[] = "UEAdministrator (321B) function 7 after a program that ended neither by 0B, "
                              "65B nor a user break: not measured";
    char back[256] = "";
    printf("\n-- stop text wrapped at 80 columns --\n");
    s_wrap_n = 0;
    nd100x_stop_wrap(why, wrap_line, NULL);
    CHECK(s_wrap_n == 2, "the 321B reason is two lines");
    for (int i = 0; i < s_wrap_n; i++)
    {
        CHECK(strlen(s_wrap[i]) <= 80u, "a line is 80 columns at most");
        CHECK(strncmp(s_wrap[i], "[STOP] ", 7) == 0, "each line starts [STOP]");
        if (i > 0)
        {
            strcat(back, " ");
        }
        strcat(back, s_wrap[i] + 7);
    }
    CHECK(strcmp(back, why) == 0, "the lines hold the whole reason, word for word");
    s_wrap_n = 0;
    nd100x_stop_wrap("short", wrap_line, NULL);
    CHECK(s_wrap_n == 1 && strcmp(s_wrap[0], "[STOP] short") == 0, "a short reason is one line");
}

/* MON 33B and 34B go through ndmonlib's dispatcher like every other call: they are in the session's
 * monitor-call log (and the crash-dump ring, ND100X_MON_TRACE), and the PCR change is still made here
 * (mms_alt_page_table). Before, nd100x answered both before ndmonlib saw them, so a 27B/323B loop
 * with 34B and 33B in every turn showed only 27B and 323B in sintranx's log (nd-lang
 * docs/measurements/lane-c-round13-2026-12-14.md, item 2; SINTRAN III's guest trace shows all four). */
static void test_33b_34b_in_call_log(void)
{
    printf("\n-- 33B and 34B in the monitor-call log --\n");
    char path[128];
    snprintf(path, sizeof path, "%s/calls.log", s_dir);
    CHECK(nd100x_ndmon_call_log(path) == 0, "call log on");
    g_reg->reg_PCR[CURR_LEVEL] = (uint16_t)(1u << 9 | 1u << 7); /* PT 1, APT 1 */
    uint16_t at = put_call_tail(PROG, 033);
    (void)run_program();
    CHECK(returned_where(at) == 'N', "33B: on at P+1");
    CHECK((g_reg->reg_PCR[CURR_LEVEL] >> 7 & 3u) == 2u, "33B: APT = 2");
    at = put_call_tail(PROG, 034);
    (void)run_program();
    CHECK(returned_where(at) == 'N', "34B: on at P+1");
    CHECK((g_reg->reg_PCR[CURR_LEVEL] >> 7 & 3u) == 1u, "34B: APT = PT = 1");
    mon_call_log_off(mon_session());
    char text[8192] = "";
    FILE *f = fopen(path, "r");
    if (f)
    {
        size_t n = fread(text, 1, sizeof text - 1, f);
        text[n] = '\0';
        (void)fclose(f);
    }
    CHECK(strstr(text, "MON 33B") != NULL, "33B is in the call log");
    CHECK(strstr(text, "MON 34B") != NULL, "34B is in the call log");
    g_reg->reg_PCR[CURR_LEVEL] = 0;
}

/* The background termination commands after a user break with no MODE job (ndmonlib BUGS M172; lane 2, nd-lang
 * docs/measurements/termination-handling-lane2-2026-12-20.md section 5: ESCAPE with user break enabled ran the
 * defined commands right after USER BREAK AT). The shell asks for job lines only while nd100x_ndmon_job_running
 * says true, so it must say true while termination commands wait. */
static void test_termination_after_user_break(void)
{
    MonSystem *const sys = mon_system();
    char line[128];
    (void)snprintf(sys->term_commands[0], sizeof sys->term_commands[0], "WHO-IS-ON");
    sys->term_count = 1;
    mon_session()->bg_term = 1;
    mon_mode_termination_user_break();
    CHECK(nd100x_ndmon_job_running(), "termination commands waiting: the shell takes job lines");
    CHECK(nd100x_ndmon_job_next(line, sizeof line) == 1 && strcmp(line, "WHO-IS-ON") == 0,
          "the termination command comes as the next line");
    CHECK(nd100x_ndmon_job_next(line, sizeof line) == 0 && !nd100x_ndmon_job_running(),
          "then nothing more");
    sys->term_count = 0;
    mon_session()->bg_term = 0;
}

int main(void)
{
    printf("=== MON through ndmonlib in shell mode ===\n");
    if (!mkdtemp(s_dir))
    {
        perror("mkdtemp");
        return 1;
    }
    atexit(remove_dir);
    if (chdir(s_dir) != 0)
    {
        perror(s_dir);
        return 1;
    }
    fixture();

    if (!nd100x_ndmon_available())
    {
        printf("FAIL: this build has no ndmonlib (external/ndmonlib not checked out)\n");
        return 1;
    }

    test_normal_mode_traps_to_level_14();

    nd100x_ndmon_enable(capture_char, NULL, NULL, NULL);
    test_2b();
    test_other_terminal();
    test_typed_byte();
    test_22b();
    test_162b();
    test_no_form_stops();
    test_two_bank_prog();
    test_prog_last_page();
    test_swap_copy_last_page();
    test_segment_above_page_777();
    test_16b_terminal_type();
    test_own_commands();
    test_312b_262b();
    test_1b_terminal_input();
    test_1b_device0_command_line();
    test_310b_waits_for_line();
    test_shell_parity();
    test_stop_wrap();
    test_33b_34b_in_call_log();
    test_termination_after_user_break();

    /* Back to normal: the handler is gone again. */
    test_normal_mode_traps_to_level_14();

    printf("\n%d passed, %d failed\n", s_passed, s_failed);
    return (s_failed == 0) ? 0 : 1;
}
