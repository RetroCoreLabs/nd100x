/*
 * test_load_bpun.c - Unit tests for the BPUN loader's start address.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * Exercises the REAL loader by #including src/ndlib/load_bpun.c and stubbing its
 * two externals (physical memory write + disasm hook), as test_load_prog.c does.
 *
 * Two shapes of BPUN occur on real packs:
 *  - an octal preamble "start/...", CR-separated octal words, then "boot!"
 *    (M2.BPUN from MAC: "164316/146101" ...);
 *  - an empty preamble: NUL bytes and then '!' (63 NUL bytes in
 *    (SYSTEM)DMAC-1915G:BPUN; load 064000B, 070000B words, checksum 046101B, action 0).
 *    Such a file carries no start address: hasStart must stay false.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>
#include <unistd.h>

void mms_write_physical_memory(int physical_address, uint16_t value, bool privileged);
void mms_dma_write_physical_memory(int physical_address, uint16_t value);
void disasm_addword(uint16_t addr, uint16_t myword);

static uint16_t g_mem[65536];
void mms_write_physical_memory(int physical_address, uint16_t value, bool privileged)
{
    (void)privileged;
    if (physical_address >= 0 && physical_address < 65536)
    {
        g_mem[physical_address] = value;
    }
}
void mms_dma_write_physical_memory(int physical_address, uint16_t value)
{
    mms_write_physical_memory(physical_address, value, false);
}
int g_disasm = 0;
void disasm_addword(uint16_t addr, uint16_t myword)
{
    (void)addr;
    (void)myword;
}

#include "../src/ndlib/load_bpun.c"

static int g_checks = 0, g_fails = 0;
#define CHECK(cond, ...)                                                                           \
    do                                                                                             \
    {                                                                                              \
        g_checks++;                                                                                \
        if (!(cond))                                                                               \
        {                                                                                          \
            g_fails++;                                                                             \
            printf("  FAIL: ");                                                                    \
            printf(__VA_ARGS__);                                                                   \
            printf("  [%s:%d]\n", __FILE__, __LINE__);                                             \
        }                                                                                          \
    } while (0)

static void put_be16(FILE *f, uint16_t v)
{
    fputc((v >> 8) & 0xFF, f);
    fputc(v & 0xFF, f);
}

/* Write a BPUN: 'preamble' bytes (may be NULs), '!', address, count, data, checksum, action. */
static FILE *make_bpun(const char *preamble, size_t plen, uint16_t addr, const uint16_t *data,
                       uint16_t n)
{
    FILE *f = tmpfile();
    if (!f)
    {
        return NULL;
    }
    fwrite(preamble, 1, plen, f);
    fputc('!', f);
    put_be16(f, addr);
    put_be16(f, n);
    uint16_t sum = 0;
    for (uint16_t i = 0; i < n; i++)
    {
        put_be16(f, data[i]);
        sum = (uint16_t)(sum + data[i]);
    }
    put_be16(f, sum);
    put_be16(f, 0); /* action */
    rewind(f);
    return f;
}

/* Empty preamble, as DMAC-1915G: no start address in the file. */
static void test_empty_preamble_has_no_start(void)
{
    char pre[63];
    memset(pre, 0, sizeof pre);
    const uint16_t data[3] = {0111111, 0122222, 0033333};
    FILE *f = make_bpun(pre, sizeof pre, 064000, data, 3);
    BPUN_Header h = {0};
    bool ok = load_bpun_stream(f, &h);
    fclose(f);
    CHECK(ok, "empty preamble: parsed");
    CHECK(!h.hasStart, "empty preamble: hasStart must be false (no start in the file)");
    CHECK(h.address == 064000, "address %06o", h.address);
    CHECK(h.count == 3, "count %u", h.count);
    CHECK(h.checksum == h.calculatedChecksum, "checksum %06o vs %06o", h.checksum,
          h.calculatedChecksum);
    CHECK(g_mem[064000] == 0111111 && g_mem[064002] == 0033333, "data placed at 064000B");
}

/* Octal preamble with a start: "164316/146101" CR LF ... "000001!" as in M2.BPUN. */
/* The preamble of a file made with )9BPUN: the bootstrap at 164316B ends with 125001 (JMP I *+1)
 * and the program's start address, then "164316!" starts the bootstrap. DITAP-1880D:BPUN ends
 * "125001 000070 164316!", FMAC-1408D:BPUN "125001 177777 160616!". */
static void test_program_start_is_the_bootstraps_jump(void)
{
    static const char pre[] = "\r\n164316/146101\r\n134021\r\n000000\r\n125001\r\n000070\r\n164316";
    const uint16_t data[1] = {0123456};
    FILE *f = make_bpun(pre, sizeof pre - 1, 01000, data, 1);
    BPUN_Header h = {0};
    bool ok = load_bpun_stream(f, &h);
    fclose(f);
    CHECK(ok, "bootstrap preamble: parsed");
    CHECK(h.start == 0164316, "the bootstrap lies at %06o", h.start);
    CHECK(h.boot == 000070, "the program starts at %06o, 000070 expected", h.boot);
}

static void test_octal_preamble_has_start(void)
{
    static const char pre[] = "\r\n164316/146101\r\n134021\r\n000001";
    const uint16_t data[1] = {0123456};
    FILE *f = make_bpun(pre, sizeof pre - 1, 01000, data, 1);
    BPUN_Header h = {0};
    bool ok = load_bpun_stream(f, &h);
    fclose(f);
    CHECK(ok, "octal preamble: parsed");
    CHECK(h.hasStart, "octal preamble: hasStart must be true");
    CHECK(h.start == 0164316, "start %06o", h.start);
    CHECK(g_mem[01000] == 0123456, "data placed at 001000B");
}

/* No bootstrap, only the Start and Boot fields of docs/BPUN-FILE-FORMAT.md: "42" CR LF "0!", as
 * the ND-100 assembler writes them. The program starts at the Start field, whatever Boot is. */
static void test_start_field_without_a_bootstrap(void)
{
    static const char *const pre[] = {"42\r\n0", "42\r\n100"};
    const uint16_t data[1] = {0123456};
    for (size_t i = 0; i < sizeof pre / sizeof pre[0]; i++)
    {
        FILE *f = make_bpun(pre[i], strlen(pre[i]), 0, data, 1);
        BPUN_Header h = {0};
        bool ok = load_bpun_stream(f, &h);
        fclose(f);
        CHECK(ok, "no bootstrap %zu: parsed", i);
        CHECK(h.hasStart, "no bootstrap %zu: the file gives a start address", i);
        CHECK(h.boot == 042, "no bootstrap %zu: starts at %06o, 000042 expected", i, h.boot);
    }
}

int main(void)
{
    test_start_field_without_a_bootstrap();
    test_empty_preamble_has_no_start();
    test_octal_preamble_has_start();
    test_program_start_is_the_bootstraps_jump();
    printf("load_bpun: %d checks, %d failed\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
