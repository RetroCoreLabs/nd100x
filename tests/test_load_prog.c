/*
 * test_load_prog.c - Unit tests for the SINTRAN :PROG loader.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * Exercises the REAL loader by #including src/ndlib/load_prog.c and stubbing its
 * two externals (WritePhysicalMemory + disasm hook), so the header parsing,
 * bank-1 word math and big-endian data placement are tested exactly as shipped,
 * without the machine or the CPU.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>
#include <unistd.h>

/* ---- Stubs for load_prog.c's externals -------------------------------- */
/* Stubs for the real functions in src/cpu (cpu_protos.h); prototypes match. */
void mms_dma_write_physical_memory(int physical_address, uint16_t value);
void disasm_addword(uint16_t addr, uint16_t myword);

/* Two banks of 64K words: Bank 2 is written at a physical base above Bank 1. The loader
 * writes as a DMA transfer does (memory, never the page-table shadow memory); the shell
 * test test_ndmon_shell.c test_prog_last_page checks that with the real memory code. */
static uint16_t g_mem[2 * 65536];
static int g_writes;
void mms_dma_write_physical_memory(int physical_address, uint16_t value)
{
    if (physical_address >= 0 && physical_address < 2 * 65536)
    {
        g_mem[physical_address] = value;
        g_writes++;
    }
}
int g_disasm = 0;
void disasm_addword(uint16_t addr, uint16_t myword)
{
    (void)addr;
    (void)myword;
}

#include "../src/ndlib/load_prog.c"

/* ---- Tiny harness ------------------------------------------------------ */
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

/* Write a synthetic 1-bank :PROG: header (6 words) padded to 512 bytes,
 * then 'n' big-endian data words. Returns the temp path (static buffer). */
static const char *make_prog(uint16_t start, uint16_t first, uint16_t last, uint16_t f_b2,
                             uint16_t l_b2, const uint16_t *data, int n)
{
    static char path[] = "/tmp/nd100x-prog-XXXXXX";
    snprintf(path, sizeof(path), "%s", "/tmp/nd100x-prog-XXXXXX");
    int fd = mkstemp(path);
    if (fd < 0)
    {
        return NULL;
    }
    FILE *f = fdopen(fd, "wb");
    put_be16(f, start);
    put_be16(f, start); /* start, restart */
    put_be16(f, first);
    put_be16(f, last);
    put_be16(f, f_b2);
    put_be16(f, l_b2);
    for (int i = 12; i < 512; i++)
    {
        fputc(0, f); /* pad header block */
    }
    for (int i = 0; i < n; i++)
    {
        put_be16(f, data[i]);
    }
    fclose(f);
    return path;
}

static void test_one_bank(void)
{
    printf("TEST: LoadPROG 1-bank\n");
    memset(g_mem, 0, sizeof(g_mem));
    g_writes = 0;

    uint16_t data[4] = {0x1111, 0x2222, 0x3333, 0x4444};
    /* first=0o200, last=0o203 -> (203-200)+1 = 4 words; 1-bank sentinel B2. */
    const char *p = make_prog(0100, 0200, 0203, 0xFFFF, 0x0000, data, 4);
    CHECK(p != NULL, "could not create temp .prog");
    if (!p)
    {
        return;
    }

    int rc = prog_load(p, true);
    CHECK(rc == 0100, "start should be 0o100, got 0o%o", rc);
    CHECK(g_writes == 4, "should write exactly 4 words, wrote %d", g_writes);
    CHECK(g_mem[0200] == 0x1111, "word@0o200 = 0x%04X, want 0x1111", g_mem[0200]);
    CHECK(g_mem[0201] == 0x2222, "word@0o201 = 0x%04X, want 0x2222", g_mem[0201]);
    CHECK(g_mem[0202] == 0x3333, "word@0o202 = 0x%04X, want 0x3333", g_mem[0202]);
    CHECK(g_mem[0203] == 0x4444, "word@0o203 = 0x%04X, want 0x4444", g_mem[0203]);
    CHECK(g_mem[0177] == 0 && g_mem[0204] == 0, "must not write outside the bank");

    PROG_Header h = {0};
    CHECK(prog_get_last_header(&h), "GetLastPROGHeader should succeed");
    CHECK(h.startAddress == 0100 && h.firstBank1 == 0200 && h.lastBank1 == 0203,
          "header fields wrong: start=0o%o first=0o%o last=0o%o", h.startAddress, h.firstBank1,
          h.lastBank1);
    CHECK(h.twoBank == false, "1-bank image must have twoBank == false");
    unlink(p);
}

/* Write a 2-bank :PROG in the real layout (prog-fileformat.md 1 and 3.2): header block,
 * Bank 1 words from 0x200, zero hole, Bank 2 words from 0x20200 with no second header.
 * 0x20000..0x201FF is the last 256 words of the Bank 1 address space (0x200 + 64K words =
 * 0x20200); 'poison' words are written there, so a loader reading Bank 2 from 0x20000 would
 * load the wrong words (load_prog.c gives the measurement). */
static const char *make_prog_two_bank(uint16_t start, uint16_t f1, uint16_t l1, const uint16_t *b1,
                                      uint16_t f2, uint16_t l2, const uint16_t *b2)
{
    static char path[] = "/tmp/nd100x-prog2-XXXXXX";
    snprintf(path, sizeof(path), "%s", "/tmp/nd100x-prog2-XXXXXX");
    int fd = mkstemp(path);
    if (fd < 0)
    {
        return NULL;
    }
    FILE *f = fdopen(fd, "wb");
    put_be16(f, start);
    put_be16(f, start);
    put_be16(f, f1);
    put_be16(f, l1);
    put_be16(f, f2);
    put_be16(f, l2);
    long pos = 12;
    for (; pos < 512; pos++)
    {
        fputc(0, f);
    }
    for (int i = 0; i <= (int)(l1 - f1); i++, pos += 2)
    {
        put_be16(f, b1[i]);
    }
    for (; pos < 0x20000; pos++)
    {
        fputc(0, f);
    }
    for (; pos < 0x20200; pos += 2)
    {
        put_be16(f, 0xBEEF); /* Bank 1 address space 0177400B..0177777B, not Bank 2 */
    }
    for (int i = 0; i <= (int)(l2 - f2); i++)
    {
        put_be16(f, b2[i]);
    }
    for (int i = 0; i < 256; i++)
    {
        put_be16(f, 0xDEAD); /* behind Bank 2: must never be loaded */
    }
    fclose(f);
    return path;
}

static void test_two_bank_load(void)
{
    printf("TEST: LoadPROG 2-bank: Bank 1 at physical = virtual, Bank 2 from 0x20200 at the base\n");
    memset(g_mem, 0, sizeof(g_mem));
    g_writes = 0;

    const uint16_t b1[3] = {0x1001, 0x1002, 0x1003};
    const uint16_t b2[4] = {0x2001, 0x2002, 0x2003, 0x2004};
    /* Bank 1 at 0o100..0o102, Bank 2 at 0o40..0o43, start 0o101. */
    const char *p = make_prog_two_bank(0101, 0100, 0102, b1, 040, 043, b2);
    CHECK(p != NULL, "could not create temp .prog");
    if (!p)
    {
        return;
    }

    int rc = prog_load(p, false);
    CHECK(rc == 0101, "start should be 0o101, got 0o%o", rc);
    CHECK(g_writes == 3, "prog_load writes Bank 1 only: 3 words, wrote %d", g_writes);
    CHECK(g_mem[0100] == 0x1001 && g_mem[0102] == 0x1003, "Bank 1 at physical 0o100..0o102");
    CHECK(g_mem[040] == 0, "prog_load must not put Bank 2 on top of Bank 1");

    g_writes = 0;
    int n = prog_load_bank2(p, 0x10000u, false);
    CHECK(n == 4, "prog_load_bank2 should write 4 words, got %d", n);
    CHECK(g_writes == 4, "prog_load_bank2 should write 4 words, wrote %d", g_writes);
    CHECK(g_mem[0x10000 + 040] == 0x2001, "Bank 2 word 0 = 0x%04X, want 0x2001 (from 0x20200)",
          g_mem[0x10000 + 040]);
    CHECK(g_mem[0x10000 + 043] == 0x2004, "Bank 2 word 3 = 0x%04X, want 0x2004",
          g_mem[0x10000 + 043]);
    CHECK(g_mem[0x10000 + 037] == 0 && g_mem[0x10000 + 044] == 0,
          "nothing outside Bank 2's range may be written");
    CHECK(g_mem[040] == 0 && g_mem[0100] == 0x1001, "Bank 1 area unchanged by Bank 2");

    PROG_Header h = {0};
    CHECK(prog_get_last_header(&h) && h.twoBank && h.firstBank2 == 040 && h.lastBank2 == 043,
          "header: twoBank with Bank 2 0o40..0o43");
    unlink(p);

    /* A 1-bank file has no Bank 2: nothing written, 0 returned. */
    const uint16_t one[1] = {0x5555};
    p = make_prog(0, 0, 0, 0xFFFF, 0x0000, one, 1);
    g_writes = 0;
    CHECK(p && prog_load_bank2(p, 0x10000u, false) == 0 && g_writes == 0,
          "1-bank file: prog_load_bank2 returns 0 and writes nothing");
    if (p)
    {
        unlink(p);
    }

    /* A Bank 2 in the header and no page of it in the file: the file ends before page 64
     * (byte 0x20000), the page that holds the first Bank 2 word. SINTRAN III VSX/500 L gets
     * NO SUCH PAGE (22B) reading it, gives MON 64B with error 310B and starts the program as a
     * 1-bank program (resident code 013727B..013774B, load_prog.c top). MAC:PROG and FTN:PROG
     * in the owner's test root are such files. Nothing is written. */
    p = make_prog(0, 0, 0, 0, 077777, one, 1);
    g_writes = 0;
    CHECK(p && prog_load_bank2(p, 0x10000u, false) == PROG_BANK2_NOT_ON_FILE && g_writes == 0,
          "Bank 2 not on the file: PROG_BANK2_NOT_ON_FILE, nothing written");
    CHECK(strcmp(prog_last_error(), PROG_BANK2_NOT_ON_FILE_TEXT) == 0,
          "the text is SINTRAN's error 310B: %s", prog_last_error());
    if (p)
    {
        unlink(p);
    }
    /* The same with header words 4 to 7 all 0 (MAC:PROG): Last >= First, word 6 is 0, so the
     * header asks for a Bank 2 of one word at 0. */
    p = make_prog(0, 0, 0, 0, 0, one, 1);
    CHECK(p && prog_load_bank2(p, 0x10000u, false) == PROG_BANK2_NOT_ON_FILE,
          "words 4 to 7 all 0, file ends after Bank 1: PROG_BANK2_NOT_ON_FILE");
    if (p)
    {
        unlink(p);
    }

    /* A Bank 2 cut in the middle at a page boundary: the file holds page 64 (Bank 2 words 0..)
     * and ends there, while Bank 2 needs a page after it. SINTRAN III VSX/500 L gives warning
     * 310B and starts the program as a 1-bank program: measured on lane 2 with
     * INST-ENCRYPT-A01:PROG, 73 whole pages, Bank 2 000000B..062652B (load_prog.c,
     * prog_load_bank2). Nothing is written. */
    p = make_prog_two_bank(0101, 0100, 0102, b1, 040, 043, b2);
    if (p)
    {
        /* Last Bank 2 (header word 5, byte 10) = 040 + 2000B: 1025 words, to byte 0x20A02. */
        FILE *hf = fopen(p, "r+b");
        CHECK(hf != NULL, "reopen");
        if (hf)
        {
            fseek(hf, 10, SEEK_SET);
            put_be16(hf, 040 + 02000);
            fclose(hf);
        }
        CHECK(truncate(p, 0x20800) == 0, "truncate");
    }
    g_writes = 0;
    CHECK(p && prog_load_bank2(p, 0x10000u, false) == PROG_BANK2_NOT_ON_FILE && g_writes == 0,
          "Bank 2 needs a page past the file's last page: PROG_BANK2_NOT_ON_FILE, nothing written");
    CHECK(strcmp(prog_last_error(), PROG_BANK2_NOT_ON_FILE_TEXT) == 0,
          "the text is SINTRAN's error 310B: %s", prog_last_error());
    if (p)
    {
        unlink(p);
    }

    /* Truncated Bank 2 inside the file's own last page (copied off its disc by its length):
     * still an error, not a short load passed off as good. */
    p = make_prog_two_bank(0101, 0100, 0102, b1, 040, 043, b2);
    if (p)
    {
        /* cut the file after the first two of the four Bank 2 words */
        CHECK(truncate(p, 0x20200 + 4) == 0, "truncate");
    }
    CHECK(p && prog_load_bank2(p, 0x10000u, false) == -1, "truncated Bank 2 must return -1");
    if (p)
    {
        unlink(p);
    }
    CHECK(prog_load_bank2("/nonexistent/x.prog", 0x10000u, false) == -1,
          "missing file must return -1");
}

static void test_two_bank_detect(void)
{
    printf("TEST: LoadPROG 2-bank detection (Bank 1 loaded, Bank 2 flagged)\n");
    memset(g_mem, 0, sizeof(g_mem));
    g_writes = 0;

    uint16_t data[2] = {0xAAAA, 0xBBBB};
    /* firstB2=0, lastB2=05 -> NOT the sentinel -> twoBank must be true. */
    const char *p = make_prog(026111, 0, 1, 0, 05, data, 2);
    CHECK(p != NULL, "could not create temp .prog");
    if (!p)
    {
        return;
    }

    int rc = prog_load(p, false);
    CHECK(rc == 026111, "start should be 0o26111, got 0o%o", rc);
    CHECK(g_mem[0] == 0xAAAA && g_mem[1] == 0xBBBB, "Bank 1 must still load");
    PROG_Header h = {0};
    CHECK(prog_get_last_header(&h) && h.twoBank == true, "twoBank must be detected");
    unlink(p);
}

static void test_truncated(void)
{
    printf("TEST: LoadPROG truncated image -> error\n");
    /* Header claims 4 words but only 1 is present after the 512-byte header. */
    uint16_t data[1] = {0x9999};
    const char *p = make_prog(0100, 0200, 0203, 0xFFFF, 0x0000, data, 1);
    CHECK(p != NULL, "temp");
    if (!p)
    {
        return;
    }
    int rc = prog_load(p, false);
    CHECK(rc == -1, "truncated data must return -1, got %d", rc);
    /* The text names the words the file lacks (FMAC-1920C:PROG taken off a disc by its length,
     * 28791 bytes, lacks the last byte of word 177777B). */
    CHECK(strstr(prog_last_error(), "000200B to 000203B") != NULL &&
              strstr(prog_last_error(), "000201B") != NULL &&
              strstr(prog_last_error(), "3 words short") != NULL,
          "the text names the missing words: %s", prog_last_error());
    unlink(p);
}

static void test_wrong_format(void)
{
    printf("TEST: LoadPROG bank 1 last below first -> SINTRAN error 325B\n");
    /* SINTRAN III L07 resident 013667B: LDD ,X 2 / SKP IF DD MGRE SA; when header word 3 (last of
     * bank 1) is below word 2 (first), unsigned, LDA 014027B (325B) and out. Lane 2 (lane B,
     * 2026-12-22, nd-lang ue-installer-commands-lane2-2026-12-21.md section 5.46): headers
     * 0,0,177777,0 (an empty BRF linked to a :PROG) and 0,0,5,4 answer WRONG FORMAT IN FILE and
     * the program is not started. */
    static const uint16_t firsts[2] = {0xFFFFu, 05u};
    static const uint16_t lasts[2] = {0u, 04u};
    for (int k = 0; k < 2; k++)
    {
        memset(g_mem, 0, sizeof(g_mem));
        g_writes = 0;
        uint16_t data[1] = {0x1234};
        const char *p = make_prog(0, firsts[k], lasts[k], 0xFFFF, 0x0000, data, 1);
        CHECK(p != NULL, "temp");
        if (!p)
        {
            return;
        }
        int rc = prog_load(p, false);
        CHECK(rc == PROG_WRONG_FORMAT, "bank 1 %o..%o: PROG_WRONG_FORMAT, got %d", firsts[k],
              lasts[k], rc);
        CHECK(g_writes == 0, "nothing written, wrote %d", g_writes);
        CHECK(strcmp(prog_last_error(), PROG_WRONG_FORMAT_TEXT) == 0, "the text is 325B: %s",
              prog_last_error());
        unlink(p);
    }
}

static void test_bank1_page_past_file(void)
{
    printf("TEST: LoadPROG bank 1 needs a page past the file's last page -> SINTRAN error 22B\n");
    /* Lane 2 (MON lane low boot 591, 2026-12-27): (EMULATOR)AIM:PROG from cv/BD.IMG, 8320 bytes
     * (5 pages), header words 0..6 = 0, 025257, 0, 025260, 0, 025261, 0 (od of the file): bank 1
     * 000000B..025260B needs 11 pages. Put on as (SYSTEM)AIM:PROG, typing AIM printed NO SUCH PAGE
     * and "@" came back at once. The same length and bank words here (make_prog writes the start
     * word twice): 512 header bytes and 3904 data words. */
    static uint16_t data[3904];
    for (int i = 0; i < 3904; i++)
    {
        data[i] = (uint16_t)(0x5A00u + (unsigned)i);
    }
    memset(g_mem, 0, sizeof(g_mem));
    g_writes = 0;
    const char *p = make_prog(0, 0, 025260, 0, 025261, data, 3904);
    CHECK(p != NULL, "temp");
    if (!p)
    {
        return;
    }
    int rc = prog_load(p, false);
    CHECK(rc == PROG_NO_SUCH_PAGE, "PROG_NO_SUCH_PAGE, got %d", rc);
    CHECK(g_writes == 0, "nothing written, wrote %d", g_writes);
    CHECK(strcmp(prog_last_error(), PROG_NO_SUCH_PAGE_TEXT) == 0, "the text is 22B: %s",
          prog_last_error());
    unlink(p);
}

static void test_missing(void)
{
    printf("TEST: LoadPROG missing file -> error\n");
    int rc = prog_load("/tmp/nd100x-nope-xyz.prog", false);
    CHECK(rc == -1, "missing file must return -1, got %d", rc);
}

int main(void)
{
    printf("\n========================================\n");
    printf("ND-100X :PROG Loader Unit Tests\n");
    printf("========================================\n\n");
    test_one_bank();
    test_two_bank_load();
    test_two_bank_detect();
    test_truncated();
    test_wrong_format();
    test_bank1_page_past_file();
    test_missing();
    printf("\nChecks: %d   Failures: %d\nResult: %s\n\n", g_checks, g_fails,
           g_fails ? "FAIL" : "PASS");
    return g_fails ? 1 : 0;
}
