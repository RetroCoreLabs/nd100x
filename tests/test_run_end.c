/*
 * test_run_end.c - how nd100_run_execute says a run ended (src/ndmon/nd100_run.c).
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * MON 0B LEAVE writes a stop notice into the glue too ("Program exit (MON 0B LEAVE)"), so the
 * notice alone cannot tell a stop from the program's own end; Nd100MonGlue.program_ended does.
 * Two one-word programs, each a :BPUN made in a folder under /tmp:
 *     153000B   MON 0B LEAVE        -> ND100_RUN_ENDED
 *     153145B   MON 145B            -> ND100_RUN_MON_STOP (ndmonlib has no 145B)
 * each run three ways: with no host handler (the library's own glue), with a host handler that
 * makes the call on a second thread and gives its glue in Nd100RunRequest.mon_glue, and with a
 * host handler and no mon_glue (the end is not known, and the run says so).
 *
 * Also which ends write a dump (nd100_dump.h), and what is in it.
 */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <dirent.h>
#include <sys/stat.h>
#include <ndmon/mon_config.h>
#include <ndmon/mon_dump.h>
#include <ndmon/mon_segments.h>
#include <ndmon/mon_session.h>
#include <ndmon/mon_terminal_state.h>

#include "nd100_run.h"
#include "cpu_protos.h"
#include "machine_types.h"
#include "machine_protos.h"
#include "ndlib_types.h"
#include "ndlib_protos.h"

static int g_checks = 0;
static int g_fails = 0;

static void check(int ok, const char *what)
{
    g_checks++;
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
    {
        g_fails++;
    }
}

/* ---- A :BPUN of one word at 001000B that starts there (the form of test_load_bpun.c) ---- */

static void put_be16(FILE *f, uint16_t v)
{
    fputc((v >> 8) & 0xFF, f);
    fputc(v & 0xFF, f);
}

static void make_bpun_words(const char *path, const uint16_t *words, uint16_t n)
{
    static const char pre[] = "\r\n164316/125001\r\n001000\r\n164316";
    FILE *f = fopen(path, "wb");
    fwrite(pre, 1, sizeof pre - 1, f);
    fputc('!', f);
    put_be16(f, 01000);
    put_be16(f, n);
    uint16_t sum = 0; /* the checksum: the sum of the words */
    for (uint16_t i = 0; i < n; i++)
    {
        put_be16(f, words[i]);
        sum = (uint16_t)(sum + words[i]);
    }
    put_be16(f, sum);
    put_be16(f, 0);    /* action 0: start at once */
    fclose(f);
}

static void make_bpun(const char *path, uint16_t word)
{
    make_bpun_words(path, &word, 1);
}

/* ---- The host's MON thread: one call at a time, as sintranx's SINTRAN thread does ---- */

typedef struct HostThread
{
    pthread_mutex_t lock;
    pthread_cond_t cond;
    Nd100MonGlue *glue;
    uint16_t mon_number;
    int busy;
    int quit;
} HostThread;

static volatile int g_alt_at_120 = -1; /* mon_program()->alternative_page_table at the last 120B */

static void *host_thread_main(void *p)
{
    HostThread *t = (HostThread *)p;
    pthread_mutex_lock(&t->lock);
    for (;;)
    {
        while (!t->busy && !t->quit)
        {
            pthread_cond_wait(&t->cond, &t->lock);
        }
        if (t->quit)
        {
            break;
        }
        pthread_mutex_unlock(&t->lock);
        if (t->mon_number == 0120u)
        {
            /* what ndmonlib knows of the page table when 120B comes (mon_page_table_switch_told) */
            g_alt_at_120 = mon_program()->alternative_page_table ? 1 : 0;
        }
        nd100_mon_glue_call(t->glue, t->mon_number);
        pthread_mutex_lock(&t->lock);
        t->busy = 0;
        pthread_cond_broadcast(&t->cond);
    }
    pthread_mutex_unlock(&t->lock);
    return NULL;
}

static void host_handler(void *context, uint16_t mon_number)
{
    HostThread *t = (HostThread *)context;
    pthread_mutex_lock(&t->lock);
    t->mon_number = mon_number;
    t->busy = 1;
    pthread_cond_broadcast(&t->cond);
    while (t->busy)
    {
        pthread_cond_wait(&t->cond, &t->lock);
    }
    pthread_mutex_unlock(&t->lock);
}

typedef enum Mode
{
    NO_HANDLER,
    HOST_HANDLER,
    HOST_HANDLER_NO_GLUE
} Mode;

static HostThread g_thread;
static volatile int *g_stop;   /* Nd100RunRequest.stop_flag of the next run */
static int g_steps;            /* the run library's own ndmonlib steps (mon_enter) */

static int host_enter(void *host, int (*fn)(void *arg), void *arg)
{
    (void)host;
    g_steps++;
    return fn(arg);
}

/* How many .DUMP files the folder holds. */
static int dumps(const char *dir)
{
    int n = 0;
    DIR *const d = opendir(dir);
    const struct dirent *e;
    while (d && (e = readdir(d)) != NULL)
    {
        const size_t len = strlen(e->d_name);
        n += len > 5 && strcmp(&e->d_name[len - 5], ".DUMP") == 0;
    }
    if (d)
    {
        closedir(d);
    }
    return n;
}

/* The dump file: its text holds `line`, its blocks are good, and memory at 001000B is `word`
 * (page 0 of page table 1, where the loader puts the program). */
static int dump_holds(const char *path, const char *line, unsigned word)
{
    static uint8_t bytes[4000000];
    char why[200] = "";
    MonDumpFile f;
    MonDumpBlock b;
    FILE *const in = fopen(path, "rb");
    const size_t n = in ? fread(bytes, 1, sizeof bytes, in) : 0;
    if (in)
    {
        fclose(in);
    }
    if (mon_dump_file_open(&f, bytes, n, why, sizeof why) != 0)
    {
        printf("  %s: %s\n", path, why);
        return 0;
    }
    char text[20000];
    snprintf(text, sizeof text, "%.*s", (int)(f.text_end - f.text_at), (const char *)&bytes[f.text_at]);
    if (strstr(text, line) == NULL)
    {
        printf("  not there: %s\n%s\n", line, text);
        return 0;
    }
    int blocks = 0;
    int r;
    while ((r = mon_dump_file_next(&f, &b, why, sizeof why)) == 1 && b.crc_ok)
    {
        blocks++;
    }
    const uint8_t *page = NULL;
    uint32_t size = 0;
    bool zero = false;
    if (r != 0 || blocks < 11 || mon_dump_file_find(&f, "MEM ", &b, why, sizeof why) != 1 ||
        mon_dump_memory_page(&b, '1', 0, &page, &size, &zero) != 1 || !page || size != 2048)
    {
        printf("  %d blocks, %s\n%s\n", blocks, why, text);
        return 0;
    }
    return ((unsigned)page[2 * 01000] << 8 | page[2 * 01000 + 1]) == word;
}

/* What 321B function 7 would give now, on the console's session (the runs here give no session):
 * the three words of an ERROR 24 end, and then, read again, 0 0. */
static int last_error_is(uint16_t w0, uint16_t w1, uint16_t w2)
{
    MonSession *const before = mon_session_serve(&mon_system()->console);
    uint16_t words[3] = {0, 0, 0};
    const uint32_t n = mon_last_error_take(words);
    uint16_t again[3] = {1, 1, 1};
    const uint32_t n2 = mon_last_error_take(again);
    (void)mon_session_serve(before);
    return n == 3u && words[0] == w0 && words[1] == w1 && words[2] == w2 && n2 == 2u &&
           again[0] == 0u && again[1] == 0u;
}

static Nd100RunEnd run(const char *path, Mode mode, Nd100RunResult *res)
{
    Nd100MonGlue glue;
    memset(&glue, 0, sizeof glue);
    glue.collect_stop = 1;
    g_thread.glue = &glue;

    Nd100RunRequest req;
    memset(&req, 0, sizeof req);
    req.stop_flag = g_stop;
    req.mon_enter = host_enter;
    if (mode != NO_HANDLER)
    {
        req.mon_handler = host_handler;
        req.mon_context = &g_thread;
        req.mon_glue = (mode == HOST_HANDLER) ? &glue : NULL;
    }
    char why[512];
    const Nd100RunEnd end = nd100_run_program(&req, path, res, why, sizeof why);
    check(cpu_get_run_mode() == CPU_SHUTDOWN, "the CPU is stopped after the run");
    return end;
}


/* ---- The registers a program starts with, and a reentrant subsystem (nd100_run_load_reentrant) ----
 * Lane 2 (SINTRAN III VSX/500 L on nd100x, nd-lang docs/measurements/reentrant-subsystem-start-2026-12-09.md
 * section 5, probe REGSA): a :PROG and a subsystem DUMP-PROGRAM-REENTRANT made both start with X T A D L B
 * as the program before left them at its MON 0; the start sets none of its own. */

/* A one-bank :PROG: the 6-word header (start, restart, Bank 1 first and last, no Bank 2) padded to
 * 512 bytes, then the words from address 0 (test_load_prog.c has the same layout). */
static void make_prog(const char *path, const uint16_t *words, uint16_t n)
{
    FILE *f = fopen(path, "wb");
    if (!f)
    {
        perror(path);
        return;
    }
    put_be16(f, 0);
    put_be16(f, 0);
    put_be16(f, 0);
    put_be16(f, (uint16_t)(n - 1u));
    put_be16(f, 0xFFFF);
    put_be16(f, 0x0000);
    for (int i = 12; i < 512; i++)
    {
        fputc(0, f);
    }
    for (uint16_t i = 0; i < n; i++)
    {
        put_be16(f, words[i]);
    }
    fclose(f);
}

/* ---- MON 205B function 0: ERROR 14 OUTSIDE SEGMENT BOUNDS at the return (ndmonlib mon_205B_Debug.c) ----
 * Lane 2 (nd-lang docs/measurements/round28-lane2-2026-12-13.md section 1, DEBUGGER:PROG, and
 * error-device-report-faults-lane2-2026-12-11.md section 3, probe ERDB): function 0 makes the debugger
 * data segment the program's first active segment, the call comes back at P+2, and the fetch there
 * finds page 0 in no segment: "  ERROR 14 AT <P+2>; OUTSIDE SEGMENT BOUNDS", "PAGE NO.:     100".
 * SAA 0, SAT 0, MON 205B at 2, MON 0B: the fault at 4. */
static void debug_call_error14(const char *root)
{
    static const uint16_t words[] = {0170400, 0171000, 0153205, 0153000};
    char path[600];
    snprintf(path, sizeof path, "%s/DEBUGT.PROG", root);
    make_prog(path, words, 4);
    static const Mode modes[] = {NO_HANDLER, HOST_HANDLER};
    for (int m = 0; m < 2; m++)
    {
        Nd100RunResult res;
        alarm(10);
        const Nd100RunEnd end = run(path, modes[m], &res);
        alarm(0);
        printf("  205B: end %d text '%s'\n", (int)end, res.text);
        check(end == ND100_RUN_FAULT &&
                  strcmp(res.text, "\n  ERROR 14 AT      4; OUTSIDE SEGMENT BOUNDS\nPAGE NO.:     100") == 0,
              m == 0 ? "205B function 0: ERROR 14 AT 4, PAGE NO. 100 at the return's fetch"
                     : "the same with the host's monitor call handler");
    }
    unlink(path);
}

/* A :PROG whose header asks for a Bank 2 the file does not hold: words 4 to 7 all 0 (Bank 2 0..0,
 * word 6 0), the file ending after Bank 1, as (SYSTEM)MAC:PROG of the owner's test root (93696
 * bytes: the header block and Bank 1 045000B..177777B). SINTRAN III VSX/500 L reads Bank 2, gets
 * NO SUCH PAGE (22B), gives MON 64B with error 310B "WARNING; NO SUCH PAGE IN DATA BANK, PROGRAM
 * STARTS AS 1-BANK" and starts the program as a 1-bank program (resident code 013727B..013774B,
 * src/ndlib/load_prog.c top). Before, the loader refused it: "Could not load Bank 2". */
static void prog_bank2_not_on_file(const char *root)
{
    char path[600], why[512];
    snprintf(path, sizeof path, "%s/NOBANK2.PROG", root);
    FILE *f = fopen(path, "wb");
    if (!f)
    {
        perror(path);
        check(false, "NOBANK2.PROG written");
        return;
    }
    static const uint16_t hdr[8] = {0, 0, 0, 0, 0, 0, 0, 0}; /* start 0, Bank 1 0..0, Bank 2 0..0 */
    for (int i = 0; i < 8; i++)
    {
        put_be16(f, hdr[i]);
    }
    for (int i = 16; i < 512; i++)
    {
        fputc(0, f);
    }
    put_be16(f, 0153000); /* 0: MON 0B */
    fclose(f);

    Nd100Loaded loaded;
    check(nd100_run_load(path, false, &loaded, why, sizeof why) == ND100_LOAD_ARMED,
          "a :PROG whose Bank 2 is not on the file is loaded and armed");
    printf("  why '%s' notice '%s'\n", why, loaded.notice);
    check(loaded.is_prog && !loaded.two_bank, "and starts as a 1-bank program");
    check(strcmp(loaded.notice, "WARNING; NO SUCH PAGE IN DATA BANK, PROGRAM STARTS AS 1-BANK") == 0,
          "with SINTRAN's warning 310B as the notice");
    Nd100RunResult res;
    check(run(path, NO_HANDLER, &res) == ND100_RUN_ENDED, "NOBANK2:PROG runs to its MON 0B");
    unlink(path);

    /* An ordinary 1-bank :PROG gives no notice. */
    static const uint16_t leave_only[] = {0153000};
    snprintf(path, sizeof path, "%s/ONEBANK.PROG", root);
    make_prog(path, leave_only, 1);
    check(nd100_run_load(path, false, &loaded, why, sizeof why) == ND100_LOAD_ARMED &&
              loaded.notice[0] == '\0',
          "a 1-bank :PROG: no notice");
    unlink(path);
}

/* A 2-bank :PROG starts with status bit 0 (PTM) set, so its data references (X, B, indirect)
 * go through the alternative page table, Bank 2, from its first instruction. Lane 2 (SINTRAN III
 * VSX/500 L on nd100x, nd-lang probe PTMT, docs/measurements/test-system-layout-2026-12-13.md lane C
 * round 4): LDX, LDA ,X of word 2000B, printed before and after MON 33B, gave 2 and 2 (Bank 1 holds
 * 1 there, Bank 2 holds 2); nd100x gave 1 and 2. Here: LDX 3, LDA ,X 0, MON 0B, 002000B. */
static void prog_two_bank_starts_with_ptm(const char *root)
{
    char path[600];
    snprintf(path, sizeof path, "%s/PTMT.PROG", root);
    FILE *f = fopen(path, "wb");
    if (!f)
    {
        perror(path);
        check(false, "PTMT.PROG written");
        return;
    }
    static const uint16_t hdr[7] = {0, 0, 0, 02000, 02000, 02000, 0};
    for (int i = 0; i < 7; i++)
    {
        put_be16(f, hdr[i]);
    }
    for (int i = 14; i < 512; i++)
    {
        fputc(0, f);
    }
    static const uint16_t code[4] = {0054003, 0046000, 0153000, 0002000};
    for (unsigned a = 0; a <= 02000u; a++)
    {
        put_be16(f, a < 4u ? code[a] : a == 02000u ? 1u : 0u);
    }
    while (ftell(f) < 0x20200L)
    {
        fputc(0, f);
    }
    put_be16(f, 2u); /* Bank 2, word 2000B */
    while (ftell(f) % 2048L != 0)
    {
        fputc(0, f);
    }
    fclose(f);
    Nd100RunResult res;
    uint16_t regs[8];
    check(run(path, NO_HANDLER, &res) == ND100_RUN_ENDED, "PTMT:PROG ends with MON 0B");
    nd100_run_registers(regs);
    check(regs[3] == 2u, "a 2-bank :PROG reads its data through Bank 2 from the start (PTM 1, lane 2 PTMT)");
    unlink(path);
}

/* Write a :PROG: start 0, Bank 1 words 0..n1-1; with b2 != NULL a Bank 2 of n2 words from 0. */
static void make_prog_banks(const char *path, const uint16_t *b1, unsigned n1, const uint16_t *b2, unsigned n2)
{
    FILE *f = fopen(path, "wb");
    if (!f)
    {
        perror(path);
        return;
    }
    const uint16_t hdr[7] = {0, 0, 0, (uint16_t)(n1 - 1u), b2 ? 0u : 0xFFFFu, b2 ? (uint16_t)(n2 - 1u) : 0u, 0};
    for (int i = 0; i < 7; i++)
    {
        put_be16(f, hdr[i]);
    }
    while (ftell(f) < 512L)
    {
        fputc(0, f);
    }
    for (unsigned i = 0; i < n1; i++)
    {
        put_be16(f, b1[i]);
    }
    if (b2)
    {
        while (ftell(f) < 0x20200L)
        {
            fputc(0, f);
        }
        for (unsigned i = 0; i < n2; i++)
        {
            put_be16(f, b2[i]);
        }
    }
    while (ftell(f) % 2048L != 0)
    {
        fputc(0, f);
    }
    fclose(f);
}

/* The memory a :PROG finds: what the programs before it on the terminal left, in Bank 1 and in Bank 2,
 * outside the words its own file loads. Lane 2 (SINTRAN III VSX/500 L on nd100x, nd-lang probes FL1, FL2,
 * RD1, RD2, PP1, PP2, docs/measurements/test-system-layout-2026-12-13.md lane C round 4): after FL1 and
 * FL2 had filled both banks, RD1 and RD2 read the fill in every page 1-77B, PP1 and PP2 the words of
 * their own pages below and above what their files hold. Here W2 writes 033333B to Bank 2 and 044444B
 * to Bank 1 at 12000B and R2 reads both back.
 * (A 1-bank :PROG after MON 33B: open in BUGS.md, see machine_prog_map_two_bank.) */
static void prog_memory_kept(const char *root)
{
    char path[600];
    Nd100RunResult res;
    uint16_t regs[8];
    static const uint16_t w2[] = {0054007, 0044007, 0006000, 0174000, 0044005, 0006000, 0153000,
                                  0012000, 0033333, 0044444};
    static const uint16_t r2[] = {0054005, 0046000, 0174000, 0052000, 0153000, 0012000};
    static const uint16_t zero[] = {0};
    snprintf(path, sizeof path, "%s/W2.PROG", root);
    make_prog_banks(path, w2, 10, zero, 1);
    check(run(path, NO_HANDLER, &res) == ND100_RUN_ENDED, "W2:PROG ends with MON 0B");
    snprintf(path, sizeof path, "%s/R2.PROG", root);
    make_prog_banks(path, r2, 6, zero, 1);
    check(run(path, NO_HANDLER, &res) == ND100_RUN_ENDED, "R2:PROG ends with MON 0B");
    nd100_run_registers(regs);
    check(regs[3] == 033333u, "Bank 2 kept the word the program before wrote (lane 2, FL2 then RD2)");
    check(regs[2] == 044444u, "Bank 1 kept the word the program before wrote (lane 2, FL1 then RD1)");
    unlink(path);
    snprintf(path, sizeof path, "%s/W2.PROG", root);
    unlink(path);

}

/* MON 33B leaves status bit 0 (PTM) as it is. Lane 2 (SINTRAN III VSX/500 L on nd100x, nd-lang
 * probes P33A and P33B, docs/measurements/lane-c-round5-2026-12-14.md): a 1-bank :PROG stopped by the
 * debugger at the word after its MON 33B had PCR 004404B (alternative page table 2) and STS bit 0 = 0;
 * PED-ENG-J at its MON 34B after MON 33B the same. So the program's X-relative reads still go
 * through page table 1, and round 4's probe DMP33 read its own code words with LDA ,X after MON 33B.
 * Here: MON 33B, SAX 4, LDA ,X 0, MON 0B, 012345B: A must be 012345B, the program's own word. */
static void prog_one_bank_alt_page_table_keeps_ptm(const char *root)
{
    char path[600];
    Nd100RunResult res;
    uint16_t regs[8];
    static const uint16_t code[] = {0153033, 0171404, 0046000, 0153000, 0012345};
    snprintf(path, sizeof path, "%s/P33.PROG", root);
    make_prog_banks(path, code, 5, NULL, 0);
    check(run(path, NO_HANDLER, &res) == ND100_RUN_ENDED, "P33:PROG ends with MON 0B");
    nd100_run_registers(regs);
    check(regs[3] == 012345u, "after MON 33B a 1-bank :PROG reads its own words with LDA ,X (PTM 0, lane 2 P33A)");
    unlink(path);
}

/* A 1-bank :PROG between two 2-bank programs leaves the 2-bank area as it was. Lane 2 (round 4,
 * probes FL2, RD3, RD2, docs/measurements/lane-c-round4-2026-12-14.md section 3): RD2 read FL2's fill
 * after RD3 had run. Here W2 writes 033333B to Bank 2, a 1-bank MON 0B runs, R2 reads it back. */
static void prog_one_bank_keeps_two_bank_area(const char *root)
{
    char path[600];
    Nd100RunResult res;
    uint16_t regs[8];
    static const uint16_t w2[] = {0054007, 0044007, 0006000, 0174000, 0044005, 0006000, 0153000,
                                  0012000, 0033333, 0044444};
    static const uint16_t leave_only[] = {0153000};
    static const uint16_t r2[] = {0054005, 0046000, 0174000, 0052000, 0153000, 0012000};
    static const uint16_t zero[] = {0};
    snprintf(path, sizeof path, "%s/W2B.PROG", root);
    make_prog_banks(path, w2, 10, zero, 1);
    check(run(path, NO_HANDLER, &res) == ND100_RUN_ENDED, "W2B:PROG ends with MON 0B");
    unlink(path);
    snprintf(path, sizeof path, "%s/ONE.PROG", root);
    make_prog_banks(path, leave_only, 1, NULL, 0);
    check(run(path, NO_HANDLER, &res) == ND100_RUN_ENDED, "ONE:PROG ends with MON 0B");
    unlink(path);
    snprintf(path, sizeof path, "%s/R2B.PROG", root);
    make_prog_banks(path, r2, 6, zero, 1);
    check(run(path, NO_HANDLER, &res) == ND100_RUN_ENDED, "R2B:PROG ends with MON 0B");
    nd100_run_registers(regs);
    check(regs[3] == 033333u, "a 1-bank :PROG left the 2-bank area as it was (lane 2, FL2, RD3, RD2)");
    unlink(path);
}

/* SINTRAN III reads a monitor call's parameters through the alternative page table: GET6 (L07 resident
 * 000360B) sets the level's PCR from the program's ACTPRI (TRR PCR at 000406B), and the 6-word fetch at
 * 000645B-000673B is LDA I ,B n with status bit 0 (PTM) 1 (BSET ONE SSPTM 174200B), cleared only around
 * each STA into the working field (NDInsight tools/sintran-segment-carver/versions/L-VSX-500/resident/
 * SINTRAN-DATA_commoncode.dis). So after MON 33B a 1-bank program's parameter list is read from page
 * table 2, whatever the program's own PTM. Lane 2 (SINTRAN III VSX/500 L on nd100x, nd-lang probes ESPLG,
 * ESPLH, ESPLI, docs/measurements/core-round30-2026-12-14.md section 1): ESPLG read 000001B 000003B 000002B
 * ... behind page table 2 at its list; ESPLH copied its list there and 323B came back at P+1; ESPLE, with
 * the list in page table 1 only, got ERROR 15 (ndmonlib BUGS M45).
 * Here: MON 33B, PTM 1, the list at 040B written behind page table 2 (pointers 050B-055B, Page1A1 = 201B),
 * PTM 0, SAA 40, MON 323B, MON 0B. Page table 1 holds a list of zeros at 040B. The call must take the
 * words of page table 2: first page 201B, the measured ERROR 15 stop. */
static void mon_parameters_through_alt_page_table(const char *root)
{
    char path[600];
    Nd100RunResult res;
    uint16_t code[56];
    memset(code, 0, sizeof code);
    static const uint16_t tmpl[7] = {050u, 051u, 052u, 053u, 054u, 055u, 0201u};
    static const uint16_t to[7] = {0u, 1u, 2u, 3u, 4u, 5u, 011u};
    unsigned k = 0;
    code[k++] = 0153033u; /* MON 33B */
    code[k++] = 0174200u; /* BSET ONE SSPTM */
    code[k++] = 0171440u; /* SAX 40 */
    for (unsigned i = 0; i < 7u; i++)
    {
        code[k] = (uint16_t)(0044000u | ((48u + i - k) & 0377u)); /* LDA template[i], P-relative: page table 1 */
        k++;
        code[k++] = (uint16_t)(0006000u | to[i]);                 /* STA ,X: page table 2 (PTM 1) */
    }
    code[k++] = 0174000u; /* BSET ZRO SSPTM */
    code[k++] = 0170440u; /* SAA 40 */
    code[k++] = 0153323u; /* MON 323B */
    code[k++] = 0153000u; /* MON 0B */
    for (unsigned i = 0; i < 6u; i++)
    {
        code[040u + i] = (uint16_t)(050u + i); /* page table 1: a list of zeros */
    }
    for (unsigned i = 0; i < 7u; i++)
    {
        code[48u + i] = tmpl[i];
    }
    snprintf(path, sizeof path, "%s/PTL.PROG", root);
    make_prog_banks(path, code, 56, NULL, 0);
    const Nd100RunEnd end = run(path, HOST_HANDLER, &res);
    if (end != ND100_RUN_MON_STOP || strstr(res.text, "ERROR 15") == NULL)
    {
        printf("  PTL end %d: %s\n", (int)end, res.text);
    }
    check(end == ND100_RUN_MON_STOP && strstr(res.text, "ERROR 15") != NULL,
          "after MON 33B the parameters of 323B are read through page table 2 (lane 2 ESPLH, ESPLI)");
    unlink(path);
}

/* SINTRAN III writes a monitor call's outputs through the alternative page table too: after MON 33B a 1-bank
 * program's outputs land behind page table 2 only. Lane 2 (nd-lang probe M2SGU, 2026-12-22): 57B GetUserParam's
 * five words at a list address were written behind page table 2, and the same words in the program's own page
 * stayed as they were (ndmonlib docs/BUGS.md M183). ndmonlib writes outputs through MonNd100.write_list_word
 * (mon_calling.h); nd100x gives it, writing as ndmon_read_list_word reads (status bit 0 set).
 * Here: MON 33B, PTM 1, behind page table 2: 56B's list at 100B pointing at 120B (0, 0, 0, 111B, 222B) and 57B's
 * list at 101B pointing at 130B (five 177777B); PTM 0, SAA 100, MON 56B, SAA 101, MON 57B; PTM 1, LDA ,X 33
 * and LDT ,X 34 (page table 2); PTM 0, LDX ,X 33 (page table 1, where the image holds 177777B); MON 0B.
 * 57B must give back 56B's user-defined words 3 and 4 in page table 2 and leave page table 1's word. */
static void mon_outputs_through_alt_page_table(const char *root)
{
    char path[600];
    Nd100RunResult res;
    uint16_t regs[8];
    uint16_t code[0200];
    memset(code, 0, sizeof code);
    /* page table 2 words, X-relative from 100B, and their templates at 140B in page table 1 */
    static const uint16_t off[] = {0u,   1u,   020u, 021u, 022u, 023u,
                                   024u, 030u, 031u, 032u, 033u, 034u};
    static const uint16_t val[] = {0120u, 0130u,    0u,       0u,       0u,       0111u,
                                   0222u, 0177777u, 0177777u, 0177777u, 0177777u, 0177777u};
    const unsigned n = sizeof off / sizeof off[0];
    unsigned k = 0;
    code[k++] = 0153033u; /* MON 33B */
    code[k++] = 0174200u; /* BSET ONE SSPTM */
    code[k++] = 0171500u; /* SAX 100 */
    for (unsigned i = 0; i < n; i++)
    {
        code[k] = (uint16_t)(0044000u | ((0140u + i - k) &
                                         0377u)); /* LDA template[i], P-relative: page table 1 */
        k++;
        code[k++] = (uint16_t)(0006000u | off[i]); /* STA ,X: page table 2 (PTM 1) */
        code[0140u + i] = val[i];
    }
    code[k++] = 0174000u; /* BSET ZRO SSPTM */
    code[k++] = 0170500u; /* SAA 100 */
    code[k++] = 0153056u; /* MON 56B SetUserParam */
    code[k++] = 0170501u; /* SAA 101 */
    code[k++] = 0153057u; /* MON 57B GetUserParam */
    code[k++] = 0174200u; /* BSET ONE SSPTM */
    code[k++] = 0046033u; /* LDA ,X 33: page table 2 */
    code[k++] = 0052034u; /* LDT ,X 34: page table 2 */
    code[k++] = 0174000u; /* BSET ZRO SSPTM */
    code[k++] = 0056033u; /* LDX ,X 33: page table 1 */
    code[k++] = 0153000u; /* MON 0B */
    for (unsigned i = 0; i < 5u; i++)
    {
        code[0130u + i] = 0177777u; /* page table 1: the program's own words at 57B's buffer */
    }
    snprintf(path, sizeof path, "%s/PTO.PROG", root);
    make_prog_banks(path, code, 0200, NULL, 0);
    const Nd100RunEnd end = run(path, HOST_HANDLER, &res);
    if (end != ND100_RUN_ENDED)
    {
        printf("  PTO end %d: %s\n", (int)end, res.text);
    }
    check(end == ND100_RUN_ENDED,
          "after MON 33B 57B's outputs are written, not stopped (write_list_word)");
    nd100_run_registers(regs);
    check(regs[3] == 0111u && regs[2] == 0222u,
          "after MON 33B 57B writes its words 3 and 4 behind page table 2 (lane 2 M2SGU)");
    check(regs[1] == 0177777u,
          "after MON 33B 57B leaves the program's own word in page table 1 (lane 2 M2SGU)");
    unlink(path);
}

/* nd100x tells ndmonlib when a program switches page tables (mon_program_page_table_switched, ndmonlib
 * mon_session.h; the owner's answer to question 38): true after MON 33B, false after MON 34B. ndmonlib then
 * stops 120B from a program on its alternative page table by name: lane 2 refused it with 174B after 33B (nd-lang
 * probe M2SGY; the control M2SGZ without 33B wrote the words; ndmonlib BUGS M183).
 * Here: MON 33B, MON 120B must stop on the alternative page table; MON 33B, MON 34B, MON 120B must not. */
static void mon_page_table_switch_told(const char *root)
{
    char path[600];
    Nd100RunResult res;
    static const uint16_t alt[] = {0153033u, 0153120u, 0153000u};
    static const uint16_t back[] = {0153033u, 0153034u, 0153120u, 0153000u};
    snprintf(path, sizeof path, "%s/PTS.PROG", root);
    make_prog_banks(path, alt, 3, NULL, 0);
    /* Since ndmonlib d3720ca, 120B after MON 33B is carried out (lane 2, probe LBWA), so the switch is read off
     * ndmonlib's program record at the 120B instead of off a stop. 120B here has no open file and fails. */
    g_alt_at_120 = -1;
    (void)run(path, HOST_HANDLER, &res);
    check(g_alt_at_120 == 1,
          "after MON 33B ndmonlib knows the program is on its alternative page table");
    make_prog_banks(path, back, 4, NULL, 0);
    g_alt_at_120 = -1;
    (void)run(path, HOST_HANDLER, &res);
    check(g_alt_at_120 == 0,
          "after MON 33B and 34B ndmonlib knows the program is back on its normal page table");
    unlink(path);
}

static void start_registers_and_subsystem(const char *root)
{
    char path[600], why[512];
    Nd100RunResult res;
    uint16_t regs[8];
    /* SAX 11, SAT 22, SAA 44, SAB 55, MON 0B */
    static const uint16_t setter[] = {0171411, 0171022, 0170444, 0170055, 0153000};
    snprintf(path, sizeof path, "%s/SETREG.PROG", root);
    make_prog(path, setter, 5);
    check(run(path, NO_HANDLER, &res) == ND100_RUN_ENDED, "SETREG:PROG ends with MON 0B");
    /* MON 0B alone: it shows what it started with */
    static const uint16_t leave_only[] = {0153000};
    snprintf(path, sizeof path, "%s/SHOWREG.PROG", root);
    make_prog(path, leave_only, 1);
    check(run(path, NO_HANDLER, &res) == ND100_RUN_ENDED, "SHOWREG:PROG ends with MON 0B");
    nd100_run_registers(regs);
    check(regs[1] == 011u && regs[2] == 022u && regs[3] == 044u && regs[7] == 055u,
          "a :PROG starts with X T A B the program before left at its MON 0B (lane 2, REGSA)");

    /* A :BPUN started by LOAD-BINARY gets them too. Lane 2 (nd-lang docs/measurements/lane-c-round10-2026-12-14.md
     * section 1): after PREGSA ended with X 11 T 22 A 44 D 33 L 64 B 55, LOAD-BINARY F32-MAC-1628C started at 0
     * ran PREGSA's own words still in memory, and they printed 000011 000022 000044 000033 000064 000055. */
    snprintf(path, sizeof path, "%s/SHOWREG.BPUN", root);
    make_bpun(path, 0153000);
    check(run(path, NO_HANDLER, &res) == ND100_RUN_ENDED, "SHOWREG:BPUN ends with MON 0B");
    nd100_run_registers(regs);
    check(regs[1] == 011u && regs[2] == 022u && regs[3] == 044u && regs[7] == 055u,
          "a :BPUN starts with X T A B the program before left at its MON 0B (lane 2, PREGSA then LOAD-BINARY)");
    unlink(path);

    /* A subsystem: segment 132B, one page at LOGAD 100B (program page 0), as SEGMENTS.JSON and
     * SEGMENTS/132.SEG keep it (ndmonlib mon_segments.h). LDA 2, MON 0B, 123456B. */
    snprintf(path, sizeof path, "%s/SEGMENTS.JSON", root);
    FILE *f = fopen(path, "w");
    fputs("{\"first_free\": 93, \"segments\": [{\"name\": \"REGSG\", \"number\": 90, \"file\": "
          "\"(SYSTEM)SHOWREG\", \"pages\": 1, \"logad\": 64, \"sgsta\": 57344},"
          " {\"name\": \"UNWSG\", \"number\": 92, \"file\": \"(SYSTEM)SHOWREG\", \"pages\": 2, \"logad\": 64,"
          " \"sgsta\": 57344}],"
          " \"reentrant\": [{\"name\": \"REGSUB\", \"start\": 0, \"restart\": 0, \"segment\": 90},"
          " {\"name\": \"UNWSUB\", \"start\": 0, \"restart\": 0, \"segment\": 92}]}\n",
          f);
    fclose(f);
    snprintf(path, sizeof path, "%s/SEGMENTS", root);
    mkdir(path, 0755);
    snprintf(path, sizeof path, "%s/SEGMENTS/132.SEG", root);
    f = fopen(path, "wb");
    for (unsigned w = 0; w < 1024u; w++)
    {
        put_be16(f, w == 0u ? 0044002u : w == 1u ? 0153000u : w == 2u ? 0123456u : 0u);
    }
    fclose(f);
    mon_segments_forget();

    Nd100Loaded loaded;
    MonSession *const before = mon_session_serve(&mon_system()->console);
    const Nd100LoadResult lr = nd100_run_load_reentrant("REGSUB", 0132u, 0u, &loaded, why, sizeof why);
    const uint16_t rsegm = mon_session_rt(mon_session())->w[MON_RT_RSEGM];
    (void)mon_session_serve(before);
    if (lr != ND100_LOAD_ARMED)
    {
        printf("  %s\n", why);
    }
    check(lr == ND100_LOAD_ARMED && loaded.start == 0u && gPC == 0u, "the subsystem REGSUB is armed at its start 0B");
    check(rsegm == 0132u, "RSEGM: the segment 132B (MON 167 REENT; the load made it 0 first, mon_program_load)");
    check(gX == 011u && gT == 022u && gB == 055u, "it starts with the registers the program before left");
    /* A subsystem whose segment stays inside page table 1 (one page here) keeps the 1-bank start: page table 1 for
     * both fields, status bit 0 (PTM) clear (nd100_run_load_reentrant; no lane-2 stop has read one, and the probe
     * subsystems MONSV and MONST ran with it). */
    check(g_reg->reg_PCR[CURR_LEVEL] == (uint16_t)((1u << 9) | (1u << 7)) && (g_reg->reg[gPIL][_STS] & 1u) == 0u,
          "a one-bank subsystem starts with page table 1 for both fields and PTM clear");
    Nd100RunRequest req;
    memset(&req, 0, sizeof req);
    check(nd100_run_execute(&req, &res) == ND100_RUN_ENDED, "the subsystem runs from its segment to its MON 0B");
    nd100_run_registers(regs);
    check(regs[3] == 0123456u && regs[1] == 011u, "it ran the segment's own words (A := 123456B), X kept");

    /* What such an unwritten page reads, on a fresh pack: 0 (ndmon_page_unwritten). Lane 2 (nd-lang probe MONSW case
     * 2, MONSWSUB before PMONFW, new-planc docs/measurements/reentrant-unwritten-page-2026-12-22.md): page 2, which the
     * segment file holds as 051002B, read 000000B. Only the fresh-pack case: after a program that left a swap copy
     * on the terminal's background segment, lane 2 reads that copy (062002B after PMONFW), which this machine does not
     * keep (BUGS.md, "Unwritten page after 323B is always 0"). No program before this one has made a 323B here.
     * Segment 134B, two pages at LOGAD 100B, page 1 starts 051002B: SAA 20, MON 323B (as below), LDA I 000004B,
     * MON 0B, 002000B. */
    snprintf(path, sizeof path, "%s/SEGMENTS/134.SEG", root);
    f = fopen(path, "wb");
    static const uint16_t fresh[] = {0170420u, 0153323u, 0045002u, 0153000u, 0002000u};
    static const uint16_t fresh_list[] = {026u, 027u, 030u, 031u, 032u, 033u, 0134u, 0u, 1u, 0u, 0u, 1u};
    for (unsigned w = 0; w < 2048u; w++)
    {
        put_be16(f, w < 5u ? fresh[w] : (w >= 020u && w < 034u) ? fresh_list[w - 020u] : w == 02000u ? 0051002u : 0u);
    }
    fclose(f);
    mon_segments_forget();
    MonSession *const before1 = mon_session_serve(&mon_system()->console);
    const Nd100LoadResult lr1 = nd100_run_load_reentrant("UNWSUB", 0134u, 0u, &loaded, why, sizeof why);
    (void)mon_session_serve(before1);
    if (lr1 != ND100_LOAD_ARMED)
    {
        printf("  %s\n", why);
    }
    check(lr1 == ND100_LOAD_ARMED, "the subsystem UNWSUB (read only) is armed");
    memset(&req, 0, sizeof req);
    const Nd100RunEnd rr1 = nd100_run_execute(&req, &res);
    nd100_run_registers(regs);
    if (rr1 != ND100_RUN_ENDED)
    {
        printf("  run %d: %s\n", (int)rr1, res.text);
    }
    check(rr1 == ND100_RUN_ENDED && regs[3] == 0u,
          "on a fresh pack a segment page the first 323B leaves out of the areas reads 0, not the file's 051002B "
          "(lane 2, MONSW case 2 before PMONFW)");

    /* A subsystem whose first 323B leaves a page of its segment out of the areas, unwritten (ndmonlib BUGS M139,
     * NOTIS-BG: its own segment over (0, 77B) and (110B, 60B), then a file read into 002000B, call page 101B). Lane 2
     * (nd-lang probe MONSV case 3, docs/measurements/reentrant-subsystem-start-2026-12-09.md section 7): such a page
     * is usable, 222 written there read back 222. Segment 134B, two pages at LOGAD 100B: SAA 20, MON 323B (its own
     * segment over (0, 1), (0, 0), clear flag 1), SAA 111, STA I 002000B, SAA 0, LDA I 002000B, MON 0B. */
    snprintf(path, sizeof path, "%s/SEGMENTS/134.SEG", root);
    f = fopen(path, "wb");
    static const uint16_t unw[] = {0170420u, 0153323u, 0170511u, 0005004u, 0170400u, 0045002u, 0153000u, 0002000u};
    static const uint16_t unw_list[] = {026u, 027u, 030u, 031u, 032u, 033u, 0134u, 0u, 1u, 0u, 0u, 1u};
    for (unsigned w = 0; w < 2048u; w++)
    {
        put_be16(f, w < 8u ? unw[w] : (w >= 020u && w < 034u) ? unw_list[w - 020u] : w == 02000u ? 0051002u : 0u);
    }
    fclose(f);
    mon_segments_forget();
    MonSession *const before2 = mon_session_serve(&mon_system()->console);
    const Nd100LoadResult lr2 = nd100_run_load_reentrant("UNWSUB", 0134u, 0u, &loaded, why, sizeof why);
    (void)mon_session_serve(before2);
    if (lr2 != ND100_LOAD_ARMED)
    {
        printf("  %s\n", why);
    }
    check(lr2 == ND100_LOAD_ARMED, "the subsystem UNWSUB is armed");
    memset(&req, 0, sizeof req);
    const Nd100RunEnd rr2 = nd100_run_execute(&req, &res);
    nd100_run_registers(regs);
    if (rr2 != ND100_RUN_ENDED)
    {
        printf("  run %d: %s\n", (int)rr2, res.text);
    }
    check(rr2 == ND100_RUN_ENDED && regs[3] == 0111u,
          "a segment page the first 323B leaves out of the areas, unwritten: usable, 111 written there reads 111");
    snprintf(path, sizeof path, "%s/SEGMENTS/134.SEG", root);
    remove(path);

    /* A MONITOR CALL that writes into a page of the subsystem's reentrant segment (sintranx: UE-FUNC-C START stopped
     * when 144B read DDBTABLES-E:VTM into its reentrant pages; nd-lang xmsg-200b-plan-2026-12-18.md section 21).
     * Lane 2 (nd-lang probes MONSO10 then MONSO4, docs/measurements/reentrant-segments-write-2026-12-09.md section
     * 3): after DS1D was put over pages 60B-67B, MON 113B with its array at 140000B returned (P+1), the word read
     * back the call's 000060B, a word of the page it did not write still read DS1D's, and the next program that put
     * DS1D over the pages read DS1D's own 144151B: the call's write gave the program its own copy of the page, as a
     * program's own store does. Segment 135B, one page at LOGAD 100B: LDA *+5 (the list 6), MON 113B (its array at
     * 200B), LDA I *+5 (200B), MON 0B; at 11B a second start: LDA I *-2 (200B), MON 0B. */
    snprintf(path, sizeof path, "%s/SEGMENTS.JSON", root);
    f = fopen(path, "w");
    fputs("{\"first_free\": 94, \"segments\": [{\"name\": \"MONWSG\", \"number\": 93, \"file\": "
          "\"(SYSTEM)SHOWREG\", \"pages\": 1, \"logad\": 64, \"sgsta\": 57344}],"
          " \"reentrant\": [{\"name\": \"MONWSUB\", \"start\": 0, \"restart\": 0, \"segment\": 93}]}\n",
          f);
    fclose(f);
    snprintf(path, sizeof path, "%s/SEGMENTS/135.SEG", root);
    f = fopen(path, "wb");
    static const uint16_t monw[] = {0044005u, 0153113u, 0045005u, 0153000u, 0u, 06u, 0200u, 0200u, 0u, 0045376u,
                                    0153000u};
    for (unsigned w = 0; w < 1024u; w++)
    {
        put_be16(f, w < 11u ? monw[w] : 0u);
    }
    fclose(f);
    mon_segments_forget();
    MonSession *const before3 = mon_session_serve(&mon_system()->console);
    const Nd100LoadResult lr3 = nd100_run_load_reentrant("MONWSUB", 0135u, 0u, &loaded, why, sizeof why);
    (void)mon_session_serve(before3);
    check(lr3 == ND100_LOAD_ARMED, "the subsystem MONWSUB is armed");
    memset(&req, 0, sizeof req);
    const Nd100RunEnd rr3 = nd100_run_execute(&req, &res);
    nd100_run_registers(regs);
    if (rr3 != ND100_RUN_ENDED)
    {
        printf("  run %d: %s\n", (int)rr3, res.text);
    }
    const uint16_t written = regs[3];
    check(rr3 == ND100_RUN_ENDED, "MON 113B writing into the subsystem's reentrant page returns (lane 2, MONSO10)");
    MonSession *const before4 = mon_session_serve(&mon_system()->console);
    const Nd100LoadResult lr4 = nd100_run_load_reentrant("MONWSUB", 0135u, 010u, &loaded, why, sizeof why);
    (void)mon_session_serve(before4);
    memset(&req, 0, sizeof req);
    const Nd100RunEnd rr4 = nd100_run_execute(&req, &res);
    nd100_run_registers(regs);
    check(lr4 == ND100_LOAD_ARMED && rr4 == ND100_RUN_ENDED && regs[3] == 0u,
          "the segment's own page is not changed: the next start reads 0 at 200B (lane 2, MONSO4)");
    printf("  the call wrote %06o at 200B\n", (unsigned)written);
    snprintf(path, sizeof path, "%s/SEGMENTS/135.SEG", root);
    remove(path);

    /* The same call with its array across two pages of the segment (001775B-002003B): each page gets its own copy
     * in turn. sintranx UE-FUNC-C START, after a2b6673: 144B's read into 075675B-100014B got page 36B and then
     * stopped at 076000B, because the page status register stayed locked with the first fault's page (a level 14
     * routine reads it with TRA PGS, which unlocks it; ND-06.015.02). Segment 136B, two pages at LOGAD 100B: LDA
     * *+5 (the list 6), MON 113B, LDA I *+5 (002001B), MON 0B; at 11B: LDA I *-2 (002001B), MON 0B. */
    snprintf(path, sizeof path, "%s/SEGMENTS.JSON", root);
    f = fopen(path, "w");
    fputs("{\"first_free\": 95, \"segments\": [{\"name\": \"MONXSG\", \"number\": 94, \"file\": "
          "\"(SYSTEM)SHOWREG\", \"pages\": 2, \"logad\": 64, \"sgsta\": 57344}],"
          " \"reentrant\": [{\"name\": \"MONXSUB\", \"start\": 0, \"restart\": 0, \"segment\": 94}]}\n",
          f);
    fclose(f);
    snprintf(path, sizeof path, "%s/SEGMENTS/136.SEG", root);
    f = fopen(path, "wb");
    static const uint16_t monx[] = {0044005u, 0153113u, 0045005u, 0153000u, 0u, 06u, 01775u, 02001u, 0u, 0045376u,
                                    0153000u};
    for (unsigned w = 0; w < 2048u; w++)
    {
        put_be16(f, w < 11u ? monx[w] : 0u);
    }
    fclose(f);
    mon_segments_forget();
    MonSession *const before5 = mon_session_serve(&mon_system()->console);
    const Nd100LoadResult lr5 = nd100_run_load_reentrant("MONXSUB", 0136u, 0u, &loaded, why, sizeof why);
    (void)mon_session_serve(before5);
    memset(&req, 0, sizeof req);
    const Nd100RunEnd rr5 = nd100_run_execute(&req, &res);
    if (rr5 != ND100_RUN_ENDED)
    {
        printf("  run %d: %s\n", (int)rr5, res.text);
    }
    check(lr5 == ND100_LOAD_ARMED && rr5 == ND100_RUN_ENDED,
          "MON 113B writing across two reentrant pages returns: each page gets its own copy");
    MonSession *const before6 = mon_session_serve(&mon_system()->console);
    const Nd100LoadResult lr6 = nd100_run_load_reentrant("MONXSUB", 0136u, 011u, &loaded, why, sizeof why);
    (void)mon_session_serve(before6);
    memset(&req, 0, sizeof req);
    const Nd100RunEnd rr6 = nd100_run_execute(&req, &res);
    nd100_run_registers(regs);
    check(lr6 == ND100_LOAD_ARMED && rr6 == ND100_RUN_ENDED && regs[3] == 0u,
          "the segment's second page is not changed either: the next start reads 0 at 002001B");
    snprintf(path, sizeof path, "%s/SEGMENTS/136.SEG", root);
    remove(path);

    /* A subsystem whose segment reaches page table 2 (65 pages at LOGAD 100B, so page 100B of the call is in page
     * table 2). Lane 2 (nd-lang MON lane low, boots 57 and 59: BACKUP-SYSTEM-I from the FORTRAN500 pack, segment
     * 130B, 170B pages at LOGAD 100B, stopped at its first instruction 171201B and at 171206B on level 1): PCR
     * 004404B (page table 1, alternative page table 2, ring 0) and status 170545B, bit 0 (PTM) set, so its data
     * reads go through page table 2 (the read of 171160B gave 0, not the segment's own 3). Lane 2's PCR is in the
     * 16-page-table form; in the 4-table layout used here (machine_prog_set_start_map) that is PT 1, APT 2,
     * ring 0, the start a 2-bank :PROG gets. */
    snprintf(path, sizeof path, "%s/SEGMENTS.JSON", root);
    f = fopen(path, "w");
    fputs("{\"first_free\": 96, \"segments\": [{\"name\": \"BIGSG\", \"number\": 95, \"file\": "
          "\"(SYSTEM)SHOWREG\", \"pages\": 65, \"logad\": 64, \"sgsta\": 57344}],"
          " \"reentrant\": [{\"name\": \"BIGSUB\", \"start\": 0, \"restart\": 0, \"segment\": 95}]}\n",
          f);
    fclose(f);
    snprintf(path, sizeof path, "%s/SEGMENTS/137.SEG", root);
    f = fopen(path, "wb");
    for (unsigned w = 0; w < 65u * 1024u; w++)
    {
        put_be16(f, w == 0u ? 0153000u : 0u);
    }
    fclose(f);
    mon_segments_forget();
    const Nd100LoadResult lrb = nd100_run_load_reentrant("BIGSUB", 0137u, 0u, &loaded, why, sizeof why);
    if (lrb != ND100_LOAD_ARMED)
    {
        printf("  %s\n", why);
    }
    check(lrb == ND100_LOAD_ARMED && g_reg->reg_PCR[CURR_LEVEL] == (uint16_t)((1u << 9) | (2u << 7)),
          "a two-bank subsystem starts with page table 1, alternative page table 2, ring 0 (lane 2: PCR 004404B)");
    check((g_reg->reg[gPIL][_STS] & 1u) == 1u, "a two-bank subsystem starts with status bit 0 (PTM) set (lane 2: 170545B)");
    remove(path);
    mon_segments_forget();

    check(nd100_run_load_reentrant("NOSUCH", 0133u, 0u, &loaded, why, sizeof why) == ND100_LOAD_FAILED &&
              strstr(why, "133") != NULL,
          "a segment that does not exist: not started, why names it");

    snprintf(path, sizeof path, "%s/SEGMENTS/132.SEG", root);
    remove(path);
    snprintf(path, sizeof path, "%s/SEGMENTS", root);
    rmdir(path);
    snprintf(path, sizeof path, "%s/SEGMENTS.JSON", root);
    remove(path);
    mon_segments_forget();

    /* An ESCAPE stop (the host's stop flag) of a program computing with no monitor call: the next
     * program starts with the stopped program's registers (lane 2, probe REGSW, ndmonlib BUGS M99;
     * L07 ESCOP 002170B stores the level-1 registers in the start block 144330B).
     * SAX 33, SAT 44, SAA 11, SAB 66, JMP * */
    static const uint16_t setloop[] = {0171433, 0171044, 0170411, 0170066, 0124000};
    snprintf(path, sizeof path, "%s/SETLOOP.PROG", root);
    make_prog(path, setloop, 5);
    volatile int stop = 1;
    g_stop = &stop;
    check(run(path, NO_HANDLER, &res) == ND100_RUN_ABORTED, "SETLOOP:PROG is stopped by the stop flag");
    g_stop = NULL;
    remove(path);
    snprintf(path, sizeof path, "%s/SHOWREG.PROG", root);
    check(run(path, NO_HANDLER, &res) == ND100_RUN_ENDED, "SHOWREG:PROG ends with MON 0B");
    nd100_run_registers(regs);
    check(regs[1] == 033u && regs[2] == 044u && regs[3] == 011u && regs[7] == 066u,
          "after an ESCAPE stop a :PROG starts with the stopped program's X T A B (lane 2, REGSW)");
    remove(path);
}

/* ---- An RT program from a loader segment (nd100_run_load_rt) ----
 * nd-lang docs/measurements/rt-start-lane2-2026-12-06.md: RT starts the program at START ADDRESS
 * with the other registers from its register block (all 0 the first time, what it left after),
 * the segment's words at the addresses the loader gave them, normal and alternative page table
 * the same (NPIT = APIT = 1B), ring 2. The words: at 2000B (page 1) COPY SX DA (146171B), then
 * MON 0B. Started with X 1234B, P 2000B: at the end A holds 1234B, P is after the MON. */
static void rt_image(void)
{
    static uint16_t words[0x10000];
    Nd100RtImage img;
    char why[256];
    memset(&img, 0, sizeof img);
    words[02000] = 0146175; /* COPY SX DA */
    words[02001] = 0153000; /* MON 0B */
    img.words = words;
    img.low = 02000;
    img.high = 02001;
    img.regs[0] = 02000;
    img.regs[1] = 01234;
    img.ring = 2;
    check(nd100_run_load_rt(&img, why, sizeof why) == ND100_LOAD_ARMED, "an RT image loads");
    Nd100RunRequest req;
    Nd100RunResult res;
    memset(&req, 0, sizeof req);
    check(nd100_run_execute(&req, &res) == ND100_RUN_ENDED, "the RT image runs to its MON 0B");
    uint16_t regs[8];
    nd100_run_registers(regs);
    check(regs[3] == 01234 && regs[1] == 01234, "it started with X from the register block (A := X)");
    check(regs[0] == 02002, "P after the MON 0B, as lane 2's register block showed (000045B for a MON at 44B)");
    /* a page the segment's words do not cover is not mapped: a fault, not a run in empty memory */
    words[02001] = 0004000; /* STA 0: P-relative, 2001B itself (page 1) */
    words[02002] = 0153000;
    img.high = 02002;
    img.regs[0] = 02000;
    check(nd100_run_load_rt(&img, why, sizeof why) == ND100_LOAD_ARMED, "loads again");
    check(nd100_run_execute(&req, &res) == ND100_RUN_ENDED, "a store inside its page runs");
    words[0] = 0;
    words[02000] = 0004377; /* STA -1: P-relative, 1777B (page 0) */
    words[02001] = 0153000;
    img.low = 02000;
    img.high = 02001;
    check(nd100_run_load_rt(&img, why, sizeof why) == ND100_LOAD_ARMED, "loads a third time");
    check(nd100_run_execute(&req, &res) == ND100_RUN_FAULT, "a store to page 0, outside the segment's words: a fault");
    /* The fault's own data for the host's report (an RT program's "Outside segment bounds" report gives the
     * faulting instruction and "Page number" = page table << 6 | page, nd-lang
     * docs/measurements/rt-loader-ueseg-lane2-2026-12-18.md run UE3: 277B for page table 2 page 77B). */
    check(res.at == 02000u, "the fault's P is the faulting instruction (STA -1 at 2000B)");
    check((res.fault_pgs & 01777u) == 0100u, "the fault's page: page table 1, page 0 (PGS bits 9-0 = 100B)");
    check(strncmp(res.text, "\n[STOP] ", 8) == 0, "the fault's stop text starts with an empty line and [STOP]");
    {
        /* a long fault reason in lines of 80 columns at most, each "[STOP] " (nd100_run_stop_text) */
        char text[512];
        nd100_run_stop_text(text, sizeof text,
                            "page fault at P=002001B, address 001777B: the program's page table has no page "
                            "for this address in the segment it runs in");
        int lines = 0;
        int ok = text[0] == '\n';
        for (char *p = text + 1, *e; *p && (e = strchr(p, '\n')) != NULL; p = e + 1, lines++)
        {
            ok = ok && (size_t)(e - p) <= 80u && strncmp(p, "[STOP] ", 7) == 0;
        }
        check(ok && lines == 2, "a fault reason of 128 characters is two lines of 80 columns at most");
    }

    /* Started again (REPEAT, MONYJ): P := start, the memory and the other registers as the run
     * left them. MIN 3 counts word 2003B, LDA 2 reads it, MON 0B. */
    memset(words, 0, sizeof words);
    words[02000] = 0040003; /* MIN 3: word 2003B + 1 */
    words[02001] = 0044002; /* LDA 2: A := word 2003B */
    words[02002] = 0153000; /* MON 0B */
    img.low = 02000;
    img.high = 02003;
    img.regs[0] = 02000;
    img.regs[1] = 0777;
    check(nd100_run_load_rt(&img, why, sizeof why) == ND100_LOAD_ARMED, "the counting image loads");
    check(nd100_run_execute(&req, &res) == ND100_RUN_ENDED, "it runs to its MON 0B");
    nd100_run_registers(regs);
    check(regs[3] == 1, "the first run counted to 1");
    check(nd100_run_restart_rt(02000, why, sizeof why) == ND100_LOAD_ARMED, "started again at its start address");
    check(nd100_run_execute(&req, &res) == ND100_RUN_ENDED, "the second run reaches its MON 0B");
    nd100_run_registers(regs);
    check(regs[3] == 2 && regs[1] == 0777 && regs[0] == 02003,
          "the second run counted on to 2 (memory kept), X kept, P after the MON 0B");
}

/* ---- An RT program with a second segment (nd100_run_load_rt with words2) ----
 * Lane 2, DSDS (nd-lang docs/measurements/test-content-lane2-2026-12-17.md sections 4 and 8): segment one
 * in page table NPIT 2 (its code), segment two in page table APIT 1. Segment one at 2000B: LDA ,B 3 (B 2000B), MON 0B;
 * word 2003B is 111B in segment one and 555B in segment two: the load reads segment two's word. */
static void rt_two_segments(void)
{
    static uint16_t one[0x10000], two[0x10000];
    Nd100RtImage img;
    char why[256];
    memset(&img, 0, sizeof img);
    one[02000] = 0174200; /* BSET ONE SSPTM: status bit 0 is 0 at the start (lane 2, PTA) */
    one[02001] = 0044403; /* LDA ,B 3: B + 3 = 2003B, a data access (P-relative ones use the normal table) */
    one[02002] = 0153000; /* MON 0B */
    one[02003] = 0111;
    two[02003] = 0555;
    img.words = one;
    img.low = 02000;
    img.high = 02003;
    img.words2 = two;
    img.low2 = 02000;
    img.high2 = 02003;
    img.npit = 2;
    img.apit = 1;
    img.fetch_only1 = true;
    img.regs[0] = 02000;
    img.regs[7] = 02000;
    img.ring = 1;
    check(nd100_run_load_rt(&img, why, sizeof why) == ND100_LOAD_ARMED, "an RT image with two segments loads");
    Nd100RunRequest req;
    Nd100RunResult res;
    memset(&req, 0, sizeof req);
    check(nd100_run_execute(&req, &res) == ND100_RUN_ENDED, "it runs to its MON 0B");
    uint16_t regs[8];
    nd100_run_registers(regs);
    check(regs[3] == 0555, "its data comes from segment two (A = 555B)");
    /* STA ,B 3 with segment one fetch-only (RF): the store goes through the alternative table to segment two */
    one[02001] = 0004403; /* STA ,B 3 */
    img.regs[3] = 0777;
    check(nd100_run_load_rt(&img, why, sizeof why) == ND100_LOAD_ARMED &&
              nd100_run_execute(&req, &res) == ND100_RUN_ENDED,
          "a store with two segments runs");
    check(mms_read_physical_memory((int)(ND100_RUN_BANK2_PHYS_BASE + 02003u), true) == 0777 &&
              mms_read_physical_memory(02003, true) == 0111,
          "the store landed in segment two (second 64K words), segment one's word unchanged");
    img.npit = 1;
    img.apit = 1;
    check(nd100_run_load_rt(&img, why, sizeof why) == ND100_LOAD_FAILED, "the same page table for both segments is refused");
}

/* ---- MON 33B AltPageTable from an RT program with two segments ----
 * Lane 2, probe PTA (nd-lang docs/measurements/test-content-lane2-2026-12-17.md section 11): segment one
 * (code) on page table 2, segment two on page table 1, NPIT 2B APIT 1B ring 1. Word 43B holds 111B in segment
 * one and 555B in segment two. At the start a load through B gave segment one's word (status bit 0 is 0) and,
 * with bit 0 set, segment two's (the alternative table is APIT). MON 33B takes the page table from its
 * parameter, the list read through the alternative table: list 45B (segment one: 2, segment two: 1) gave
 * page table 1, list 41B after it (segment one: 1, segment two: 2) page table 2; bit 0 stays as it was;
 * LIST-RT-DESCRIPTION then showed ACTUAL APIT 2B. */
static void rt_alt_page_table(void)
{
    static uint16_t one[0x10000], two[0x10000];
    static const uint16_t code[] = {
        0170043, /* 000 SAB 43 */
        0044400, /* 001 LDA ,B */
        0004062, /* 002 STA 64 */
        0174200, /* 003 BSET ONE SSPTM */
        0044400, /* 004 LDA ,B */
        0174000, /* 005 BSET ZRO SSPTM */
        0004052, /* 006 STA 60 */
        0170445, /* 007 SAA 45 */
        0153033, /* 010 MON 33B */
        0174200, /* 011 BSET ONE SSPTM */
        0044400, /* 012 LDA ,B */
        0174000, /* 013 BSET ZRO SSPTM */
        0004045, /* 014 STA 61 */
        0170441, /* 015 SAA 41 */
        0153033, /* 016 MON 33B */
        0174200, /* 017 BSET ONE SSPTM */
        0044400, /* 020 LDA ,B */
        0174000, /* 021 BSET ZRO SSPTM */
        0004040, /* 022 STA 62 */
        0044400, /* 023 LDA ,B (bit 0 as MON 33B left it) */
        0004037, /* 024 STA 63 */
        0153000, /* 025 MON 0B */
    };
    memset(one, 0, sizeof one);
    memset(two, 0, sizeof two);
    memcpy(one, code, sizeof code);
    one[041] = 042; one[042] = 1; one[043] = 0111; one[045] = 046; one[046] = 2;
    two[041] = 044; two[043] = 0555; two[044] = 2; two[045] = 047; two[047] = 1;
    Nd100RtImage img;
    char why[256];
    memset(&img, 0, sizeof img);
    img.words = one;
    img.low = 0;
    img.high = 064;
    img.words2 = two;
    img.low2 = 041;
    img.high2 = 047;
    img.npit = 2;
    img.apit = 1;
    img.ring = 1;
    MonRtProgram prog;
    memset(&prog, 0, sizeof prog);
    prog.actual.npit = 2;
    prog.actual.apit = 1;
    prog.actual.ring = 1;
    MonSession *const ses = mon_session();
    MonRtProgram *const rt_before = ses->rt_program;
    ses->rt_program = &prog;
    check(nd100_run_load_rt(&img, why, sizeof why) == ND100_LOAD_ARMED, "PTA's two segments load");
    Nd100RunRequest req;
    Nd100RunResult res;
    memset(&req, 0, sizeof req);
    const Nd100RunEnd end = nd100_run_execute(&req, &res);
    ses->rt_program = rt_before;
    if (end != ND100_RUN_ENDED)
    {
        printf("  PTA end %d: %s\n", (int)end, res.text);
    }
    check(end == ND100_RUN_ENDED, "PTA runs to its MON 0B");
    const int w64 = mms_read_physical_memory(064, true), w60 = mms_read_physical_memory(060, true);
    const int w61 = mms_read_physical_memory(061, true), w62 = mms_read_physical_memory(062, true);
    const int w63 = mms_read_physical_memory(063, true);
    printf("  PTA: %06o %06o %06o %06o %06o, ACTUAL APIT %u\n", w64, w60, w61, w62, w63, prog.actual.apit);
    check(w64 == 0111, "at the start status bit 0 is 0: the load reads segment one");
    check(w60 == 0555, "at the start the alternative table is APIT 1");
    check(w61 == 0555, "MON 33B, list read through page table 1 (page table 1): segment two");
    check(w62 == 0111, "MON 33B, list read through page table 1 (page table 2): segment one");
    check(w63 == 0111, "MON 33B leaves status bit 0 as it was");
    check(prog.actual.apit == 2u, "MON 33B puts its page table into ACTUAL APIT");
}

/* ---- A terminal's background memory (nd100_run_load_empty, nd100_run_place, nd100_run_start_at) ----
 * nd-lang docs/measurements/load-place-goto-2026-12-10.md: words placed stay between starts (after
 * LOAD-BINARY LBP, GOTO-USER 100 still ran LBA's words). Two blocks of lane 2's probe words (SAA
 * letter, SAT 1, MON 2B, MON 0B) at 100B and 200B; each start runs its own block to its MON 0B, and
 * the block at 100B is still there after the one at 200B ran. A block past 177777B is refused. */
static void binary_memory(void)
{
    char why[256];
    Nd100RunRequest req;
    Nd100RunResult res;
    uint16_t regs[8];
    memset(&req, 0, sizeof req);
    const uint16_t a[] = {0170401, 0153000}; /* SAA 1, MON 0B */
    const uint16_t b[] = {0170402, 0153000}; /* SAA 2, MON 0B */
    check(nd100_run_load_empty(why, sizeof why) == ND100_LOAD_HELD, "an empty memory is set up, not armed");
    check(Dbg_ReadVirtualMemoryISpace_PIL(0100, -1) == 0, "it starts as zero");
    check(nd100_run_place(0100, a, 2, why, sizeof why) == 0 && nd100_run_place(0200, b, 2, why, sizeof why) == 0,
          "two blocks placed");
    check(nd100_run_start_at(0200, why, sizeof why) == ND100_LOAD_ARMED, "armed at 200B");
    check(nd100_run_execute(&req, &res) == ND100_RUN_ENDED, "the block at 200B runs to its MON 0B");
    nd100_run_registers(regs);
    check(regs[3] == 2, "it ran 200B's words (A = 2)");
    check(nd100_run_start_at(0100, why, sizeof why) == ND100_LOAD_ARMED &&
              nd100_run_execute(&req, &res) == ND100_RUN_ENDED,
          "started again at 100B, no load");
    nd100_run_registers(regs);
    check(regs[3] == 1, "the block at 100B was kept (A = 1)");
    check(nd100_run_place(0177777, a, 2, why, sizeof why) == -1 && strstr(why, "177777") != NULL,
          "a block past 177777B: refused, why names it");
}

/* ---- An empty :PROG ----
 * Lane 2 (SINTRAN III VSX/500 L on nd100x, MON lane low boot 8b, 2026-12-25): as SYSTEM,
 * CREATE-FILE ZQEMPTY:PROG,0 and then ZQEMPTY at @ printed NO SUCH PAGE (error 22B) and @ again;
 * nothing ran. Not measured: a :PROG shorter than its header, and an empty :BPUN. */
static void empty_prog(const char *root)
{
    char path[600];
    char why[256];
    Nd100Loaded loaded;
    snprintf(path, sizeof path, "%s/ZQEMPTY.PROG", root);
    FILE *f = fopen(path, "wb");
    check(f != NULL, "empty :PROG: made");
    if (f == NULL)
    {
        return;
    }
    (void)fclose(f);
    check(nd100_run_load(path, false, &loaded, why, sizeof why) == ND100_LOAD_FAILED,
          "empty :PROG: not loaded");
    check(strcmp(why, "NO SUCH PAGE") == 0, "empty :PROG: SINTRAN's NO SUCH PAGE (22B)");
    (void)remove(path);
}

/* ---- A :PROG whose bank 1 needs a page past the file's last page ----
 * Lane 2 (MON lane low boot 591, 2026-12-27): (EMULATOR)AIM:PROG from cv/BD.IMG, 8320 bytes
 * (5 pages), bank 1 000000B..025260B (11 pages), put on as (SYSTEM)AIM:PROG: typing AIM printed
 * NO SUCH PAGE and "@" came back at once. The same length and header words here. */
static void prog_page_past_file(const char *root)
{
    char path[600];
    char why[256];
    Nd100Loaded loaded;
    snprintf(path, sizeof path, "%s/ZQAIM.PROG", root);
    FILE *f = fopen(path, "wb");
    check(f != NULL, "short :PROG: made");
    if (f == NULL)
    {
        return;
    }
    static const unsigned char head[14] = {0, 0, 0x2A, 0xAF, 0, 0, 0x2A, 0xB0, 0, 0, 0x2A, 0xB1, 0, 0};
    unsigned char page[8320];
    memset(page, 0x11, sizeof page);
    memcpy(page, head, sizeof head);
    check(fwrite(page, 1, sizeof page, f) == sizeof page, "short :PROG: 8320 bytes written");
    (void)fclose(f);
    check(nd100_run_load(path, false, &loaded, why, sizeof why) == ND100_LOAD_FAILED,
          "short :PROG: not loaded");
    printf("short :PROG: why '%s'\n", why);
    check(strcmp(why, "NO SUCH PAGE") == 0, "short :PROG: SINTRAN's NO SUCH PAGE (22B)");
    (void)remove(path);
}

/* ---- LOAD-BINARY's start state (nd100_run_start_at) ----
 * SINTRAN III L07 sets the program's page-table setting at every LOAD-BINARY start, whatever the
 * program before used (NDInsight tools/sintran-segment-carver/versions/L-VSX-500/re/
 * CARVE-ANSWER-LOAD-BINARY-START-STATE-2026-12-25.md): LOAD stores 004214 in BACTP (S3CP 071022),
 * XSETU (013571) loads PCR := BACTP AND 077777, i.e. normal page table 1, alternative page table 1,
 * ring 0; LOAD clears status bit 0 (PTM) in ESCBL (071037..071041) and RCOM (014220) leaves it 0
 * for 004214; X, T, A, D, L and B are not written (LRB from ESCBL as the previous program left it).
 * The case: PED leaves APT = 2 (MON 33B) and FTN-2090H, started next by LOAD-BINARY, then read its
 * data through page table 2 and printed zeros. Here the state PED leaves is set by hand, with PTM
 * set as well, and the start must put PCR and PTM back and keep the six registers. */
static void binary_start_state(void)
{
    char why[256];
    uint16_t regs[8];
    check(nd100_run_load_empty(why, sizeof why) == ND100_LOAD_HELD, "start state: an empty memory");
    mms_alt_page_table(true); /* the APT = 2 that MON 33B leaves (PED) */
    g_reg->reg[gPIL][_STS] |= 1u;
    g_reg->reg_PCR[CURR_LEVEL] |= 3u; /* ring 3 */
    gX = 011u;
    gT = 022u;
    gA = 033u;
    gD = 044u;
    gL = 066u;
    gB = 055u;
    check(nd100_run_start_at(0100, why, sizeof why) == ND100_LOAD_ARMED,
          "start state: armed at 100B");
    check(g_reg->reg_PCR[CURR_LEVEL] == (uint16_t)((1u << 9) | (1u << 7)),
          "start state: PCR is page table 1, alternative page table 1, ring 0 (BACTP 004214)");
    check((g_reg->reg[gPIL][_STS] & 1u) == 0u, "start state: status bit 0 (PTM) cleared");
    nd100_run_registers(regs);
    check(regs[0] == 0100u, "start state: P is the start address");
    check(regs[1] == 011u && regs[2] == 022u && regs[3] == 033u && regs[4] == 044u &&
              regs[5] == 066u && regs[7] == 055u,
          "start state: X, T, A, D, L, B kept from the program before");
    cpu_set_run_mode(CPU_STOPPED);
}

int main(void)
{
    char root[] = "/tmp/nd100x-runend-XXXXXX";
    if (!mkdtemp(root))
    {
        perror("mkdtemp");
        return 1;
    }
    char leave[600], unknown[600], priv[600], illegal[600], iot_leave[600], iot_unknown[600];
    snprintf(leave, sizeof leave, "%s/LEAVE.BPUN", root);
    snprintf(unknown, sizeof unknown, "%s/UNKNOWN.BPUN", root);
    make_bpun(leave, 0153000);
    make_bpun(unknown, 0153145);
    snprintf(priv, sizeof priv, "%s/PRIV.BPUN", root);
    make_bpun(priv, 0150401); /* IOF */
    /* IOT 161000B-161177B: SINTRAN III's level-14 handler runs monitor call (instruction AND 177B)
     * (IIC06, NDInsight SINTRAN/OS/13-INT14-HANDLER-DETAILED.md section 7.7; QED-1644L's W gives
     * IOT 161042B, 161064B and 161043B, measured on SINTRAN III VSX/500 L) */
    snprintf(iot_leave, sizeof iot_leave, "%s/IOTLEAVE.BPUN", root);
    make_bpun(iot_leave, 0161000);
    snprintf(iot_unknown, sizeof iot_unknown, "%s/IOTUNKNOWN.BPUN", root);
    make_bpun(iot_unknown, 0161145);
    snprintf(illegal, sizeof illegal, "%s/ILLEGAL.BPUN", root);

    Nd100MachineSettings s;
    char why[256];
    nd100_run_machine_defaults(&s);
    if (nd100_run_machine_start(&s, why, sizeof why) != 0)
    {
        printf("machine start failed: %s\n", why);
        return 1;
    }
    /* Work in the temporary folder, so a file made under the working folder is not left behind
     * (mon_init opens the scratch file under the root nd100x_ndmon_enable gives it). */
    char cwd[600];
    if (!getcwd(cwd, sizeof cwd) || chdir(root) != 0)
    {
        perror("chdir");
        return 1;
    }
    char user_dir[600], dump[700];
    /* the dumps: the user's dump folder beside the SINTRAN root (ndmonlib docs/dump-files.md) */
    snprintf(user_dir, sizeof user_dir, "%s-DUMPS/SYSTEM", root);
    snprintf(dump, sizeof dump, "%s/USERS.JSON", root);
    FILE *const users = fopen(dump, "w");
    if (!users)
    {
        perror(dump);
        return 1;
    }
    fputs("{\"users\": [{\"name\": \"SYSTEM\", \"directory_index\": 0, \"user_index\": 1}]}", users);
    fclose(users);
    nd100x_ndmon_enable(NULL, NULL, root, "SYSTEM");

    pthread_mutex_init(&g_thread.lock, NULL);
    pthread_cond_init(&g_thread.cond, NULL);
    pthread_t tid;
    pthread_create(&tid, NULL, host_thread_main, &g_thread);

    static const char *labels[] = {"no host handler", "host handler on a second thread, mon_glue given"};
    for (int m = 0; m < 2; m++)
    {
        Nd100RunResult res;
        char what[200];
        snprintf(what, sizeof what, "%s: MON 0B LEAVE gives ND100_RUN_ENDED", labels[m]);
        check(run(leave, (Mode)m, &res) == ND100_RUN_ENDED, what);
        snprintf(what, sizeof what, "%s: MON 145B gives ND100_RUN_MON_STOP", labels[m]);
        check(run(unknown, (Mode)m, &res) == ND100_RUN_MON_STOP, what);
        snprintf(what, sizeof what, "%s: the stop notice names MON 145B", labels[m]);
        check(strstr(res.text, "145") != NULL, what);
    }
    {
        /* SINTRAN ends a program at a privileged instruction; with no SINTRAN the CPU went on.
         * The line is SINTRAN III's, with the address after the instruction: measured on lane 2
         * (SINTRAN III VSX/500 L on nd100x, 2026-12-09), @LOAD-BINARY 100-ERRCOR-2339B stopped at
         * its IOX 303 at 004555B with "  ERROR 24 AT   4556; PRIVILEGED INSTRUCTION". */
        Nd100RunResult res;
        check(run(priv, NO_HANDLER, &res) == ND100_RUN_FAULT &&
                  strcmp(res.text, "\n  ERROR 24 AT   1001; PRIVILEGED INSTRUCTION\n") == 0,
              "IOF: ND100_RUN_FAULT with SINTRAN III's line");
        printf("  %s", res.text);
        /* The next program's 321B function 7 reads "24" (031064B), 2 and the address the line
         * printed, then 0 0 (nd-lang probes MONVA and MONVB on lane 2,
         * docs/measurements/moncall-321b-fn7-2026-12-09.md; ndmonlib mon_last_error_error24). */
        check(last_error_is(031064u, 2u, 01001u), "IOF: 321B function 7 then gives 031064B 2 1001B");
    }
    {
        /* The same for an illegal instruction, with SINTRAN's own line (lane 2, 2026-12-02) */
        static const uint16_t words[] = {0140177, 0141100, 0142501};
        for (int i = 0; i < 3; i++)
        {
            Nd100RunResult res;
            char what[200];
            make_bpun(illegal, words[i]);
            snprintf(what, sizeof what, "%06oB: ND100_RUN_FAULT with SINTRAN's line", words[i]);
            check(run(illegal, NO_HANDLER, &res) == ND100_RUN_FAULT &&
                      strcmp(res.text, "\n  ERROR 24 AT   1001; ILLEGAL INSTRUCTION\n") == 0, what);
            /* The same three words after ILLEGAL INSTRUCTION (probes MONVC and MONVD). */
            snprintf(what, sizeof what, "%06oB: 321B function 7 then gives 031064B 2 1001B", words[i]);
            check(last_error_is(031064u, 2u, 01001u), what);
        }
        Nd100RunResult res;
        check(run(leave, NO_HANDLER, &res) == ND100_RUN_ENDED, "the program after it ends with MON 0B");
    }
    {
        Nd100RunResult res;
        check(run(leave, HOST_HANDLER_NO_GLUE, &res) == ND100_RUN_MON_STOP &&
                  strstr(res.text, "mon_glue") != NULL,
              "host handler without mon_glue: ND100_RUN_MON_STOP with a text naming mon_glue");
    }

    {
        /* A program after one that used memory finds it as that program left it, outside the words
         * its own file loads (lane 2, nd-lang probes FL1/RD1 and FL2/RD2, lane C round 4 of
         * docs/measurements/test-system-layout-2026-12-13.md); a new terminal memory is
         * nd100_run_load_empty. Word 0 is the loaded program's own. */
        Nd100Loaded loaded;
        char load_why[512];
        const uint32_t probes[] = {0, 0100000u, g_nd_memsize / 2u, g_nd_memsize - 1u};
        int set = 0, zero = 0;
        for (int i = 0; i < 4; i++)
        {
            set += Dbg_WritePhysicalMemory(probes[i], 0123456u) == 0 && Dbg_ReadPhysicalMemory(probes[i]) == 0123456;
        }
        const Nd100LoadResult lr = nd100_run_load(leave, false, &loaded, load_why, sizeof load_why);
        for (int i = 0; i < 4; i++)
        {
            zero += i > 0 && Dbg_ReadPhysicalMemory(probes[i]) == 0123456;
        }
        check(set == 4 && lr == ND100_LOAD_ARMED && zero == 3, "a load keeps the memory outside its own words");
        Nd100RunResult res;
        check(run(leave, NO_HANDLER, &res) == ND100_RUN_ENDED, "and the program runs");
    }

    {
        /* Which ends write a dump */
        Nd100RunResult res;
        char loop[600];
        volatile int stop = 0;
        snprintf(loop, sizeof loop, "%s/LOOP.BPUN", root);
        make_bpun(loop, 0124000); /* JMP * */
        int have = dumps(user_dir);
        g_steps = 0;
        check(run(leave, NO_HANDLER, &res) == ND100_RUN_ENDED && !res.dump.name[0] && !res.dump.why[0] &&
                  dumps(user_dir) == have && g_steps == 1,
              "MON 0B: no dump, and no step of one (the one step is the end of the program: the terminal's "
              "strategies put back, ndmonlib M82)");
        check(run(unknown, NO_HANDLER, &res) == ND100_RUN_MON_STOP &&
                  strncmp(res.dump.name, "UNKNOWN-0", 9) == 0 && dumps(user_dir) == ++have && g_steps >= 3,
              "a monitor call stopped by name: a dump, in steps of their own (mon_enter)");
        check(run(priv, NO_HANDLER, &res) == ND100_RUN_FAULT && res.dump.name[0] && dumps(user_dir) == ++have,
              "a privileged instruction: a dump");
        snprintf(dump, sizeof dump, "%s/%.*s.DUMP", user_dir, (int)strcspn(res.dump.name, ":"), res.dump.name);
        struct stat st;
        check(stat(dump, &st) == 0 && (st.st_mode & 0777) == 0600 &&
                  dump_holds(dump, "PRIVILEGED INSTRUCTION", 0150401) &&
                  dump_holds(dump, "001000B  150401B", 0150401) && dump_holds(dump, "P=1000B", 0150401),
              "its report, its blocks and the program's memory; readable by its user only");
        make_bpun(illegal, 0140177);
        check(run(illegal, NO_HANDLER, &res) == ND100_RUN_FAULT && res.dump.name[0] && dumps(user_dir) == ++have,
              "an illegal instruction: a dump");
        snprintf(dump, sizeof dump, "%s/%.*s.DUMP", user_dir, (int)strcspn(res.dump.name, ":"), res.dump.name);
        check(dump_holds(dump, "001000B  140177B", 0140177), "which names the instruction itself");
        g_stop = &stop;
        stop = 1;
        check(run(loop, NO_HANDLER, &res) == ND100_RUN_ABORTED && !res.dump.name[0] && !res.dump.why[0] &&
                  dumps(user_dir) == have,
              "the stop flag: no dump");
        stop = ND100_RUN_STOP_DUMP;
        check(run(loop, NO_HANDLER, &res) == ND100_RUN_ABORTED && res.dump.name[0] && dumps(user_dir) == ++have,
              "the stop flag with ND100_RUN_STOP_DUMP: a dump");
        g_stop = NULL;
        check(run(leave, HOST_HANDLER_NO_GLUE, &res) == ND100_RUN_MON_STOP && !res.dump.name[0] &&
                  dumps(user_dir) == have,
              "an end that is not known: no dump");
        mon_config_set_current_user("NOBODY");
        check(run(priv, NO_HANDLER, &res) == ND100_RUN_FAULT && !res.dump.name[0] &&
                  strstr(res.dump.why, "NOBODY") && strstr(res.text, "PRIVILEGED INSTRUCTION") && dumps(user_dir) == have,
              "a user that does not exist: no dump, the reason, the same end and text");
    }

    for (int m = 0; m < 2; m++)
    {
        /* LDX *+3, MON 3B (SetEcho: 8 words at the address in X), MON 0B, the address: a page that
         * the program does not have */
        static const uint16_t words[] = {0054003, 0153003, 0153000, 0150000};
        char bad[600], load_why[512];
        snprintf(bad, sizeof bad, "%s/BADMON.BPUN", root);
        make_bpun_words(bad, words, 4);
        Nd100Loaded loaded;
        Nd100RunResult res;
        Nd100MonGlue glue;
        memset(&glue, 0, sizeof glue);
        glue.collect_stop = 1;
        g_thread.glue = &glue;
        Nd100RunRequest req;
        memset(&req, 0, sizeof req);
        req.mon_enter = host_enter;
        if (m == 1)
        {
            req.mon_handler = host_handler;
            req.mon_context = &g_thread;
            req.mon_glue = &glue;
        }
        check(nd100_run_load(bad, false, &loaded, load_why, sizeof load_why) == ND100_LOAD_ARMED, "loaded");
        mms_update_page_table_entry(1, 0150000 >> 10, Four, 0);
        check(nd100_run_execute(&req, &res) == ND100_RUN_FAULT && strstr(res.text, "MON 3B") != NULL &&
                  strstr(res.text, "read address 150000B") != NULL,
              m ? "a monitor call on a second thread that reads a page the program does not have: "
                  "ND100_RUN_FAULT, the call and the address named"
                : "the same on the program's thread");
        printf("  %d %s", (int)res.end, res.text);
    }

    mon_config_set_current_user("SYSTEM");
    /* Memory faults of the program itself, with the monitor call handler of the run library */
    static const struct
    {
        uint16_t words[4];
        uint16_t page;     /* the page taken away or changed */
        uint32_t pte;      /* its entry */
        const char *text;
    } faults[] = {
        /* LDX *+3, LDA ,X, MON 0B, the address */
        {{0054003, 0046000, 0153000, 0150000}, 064, 0, "page fault at P=001001B, address 150000B"},
        /* LDX *+3, STA ,X: a page that may be read only */
        {{0054003, 0006000, 0153000, 0150000}, 064, (3u << 29u) | 064,
         "protect violation at P=001001B, address 150000B"},
        /* LDX *+3, JMP ,X: the fetch */
        {{0054003, 0126000, 0153000, 0150000}, 064, 0, "page fault at P=150000B, address 150000B"},
        /* a page at the end of 16M words: no memory there */
        {{0054003, 0046000, 0153000, 0150000}, 064, (7u << 29u) | 037777,
         "memory out of range at P=001002B, address 77776000B"},
    };
    for (size_t i = 0; i < sizeof faults / sizeof faults[0]; i++)
    {
        char path[600], load_why[512];
        Nd100Loaded loaded;
        Nd100RunResult res;
        Nd100RunRequest req;
        memset(&req, 0, sizeof req);
        snprintf(path, sizeof path, "%s/MEMFLT.BPUN", root);
        make_bpun_words(path, faults[i].words, 4);
        check(nd100_run_load(path, false, &loaded, load_why, sizeof load_why) == ND100_LOAD_ARMED, "loaded");
        cpu_setbit_sts_msb(STS_EXTENDED_ADDRESSING, i == 3); /* 14 bits of physical page number */
        check(machine_prog_map_two_bank(NULL, 0x10000u, false) == 0, "page tables on");
        mms_update_page_table_entry(1, faults[i].page, Four, faults[i].pte);
        fflush(stdout);
        alarm(10); /* a program that repeats the instruction ends the test */
        check(nd100_run_execute(&req, &res) == ND100_RUN_FAULT && strstr(res.text, faults[i].text) != NULL,
              faults[i].text);
        alarm(0);
        printf("  %d %s  dump %s%s\n", (int)res.end, res.text, res.dump.name, res.dump.why);
        check(res.dump.name[0] != '\0', "and a dump");
    }

    {
        /* CPU time (ndmonlib mon_cpu_executed, mon_cpu_rate_set): ten SAA 1 and MON 0B are eleven
         * instructions for the user, and the rate is the CPU's speed setting (cpu_throttle_get_mhz,
         * -Z), 0.5275 MHz unless changed */
        static const uint16_t words[] = {0170401, 0170401, 0170401, 0170401, 0170401, 0170401,
                                         0170401, 0170401, 0170401, 0170401, 0153000};
        char path[600];
        Nd100RunResult res;
        snprintf(path, sizeof path, "%s/TEN.BPUN", root);
        make_bpun_words(path, words, 11);
        const uint64_t before = mon_session()->cpu_instructions[MON_CPU_ND100];
        check(run(path, NO_HANDLER, &res) == ND100_RUN_ENDED &&
                  mon_session()->cpu_instructions[MON_CPU_ND100] - before == 11u,
              "ten instructions and MON 0B: 11 instructions reported");
        check(mon_system()->cpu_per_second[MON_CPU_ND100] == 527500u, "the rate: 527500 a second");
        const double mhz = cpu_throttle_get_mhz();
        cpu_throttle_set_mhz(1.0);
        check(run(path, NO_HANDLER, &res) == ND100_RUN_ENDED &&
                  mon_system()->cpu_per_second[MON_CPU_ND100] == 1000000u,
              "-Z 1: the rate follows the speed setting");
        cpu_throttle_set_mhz(mhz);
    }

    /* A FIFO named as a program: refused, not waited for */
    static const char *const names[] = {"FIFO.BPUN", "FIFO.PROG"};
    for (int i = 0; i < 2; i++)
    {
        char fifo[600], load_why[512];
        Nd100Loaded loaded;
        snprintf(fifo, sizeof fifo, "%s/%s", root, names[i]);
        check(mkfifo(fifo, 0600) == 0, "mkfifo");
        fflush(stdout);
        alarm(10); /* an open that waits ends the test */
        check(nd100_run_load(fifo, false, &loaded, load_why, sizeof load_why) == ND100_LOAD_FAILED &&
                  strstr(load_why, "not a plain file") != NULL,
              names[i]);
        /* The text is shown to SINTRAN users (sintranx prints it on the terminal): no host path
         * in it (sintranx BUGS S75). */
        check(strstr(load_why, root) == NULL, "no host path in the refusal");
        check(i == 0 ? bpun_load(fifo, false) <= 0 : prog_load(fifo, false) == -1, "the loader alone");
        alarm(0);
    }

    {
        /* A :BPUN that is no :BPUN (text, no '!' block) and one that is empty: refused, and the
         * refusal names no host path (sintranx BUGS S75: "Could not load BPUN '/tmp/...'" was
         * printed on the user's terminal). */
        static const char *const bad[] = {"TEXT.BPUN", "EMPTY.BPUN"};
        for (int i = 0; i < 2; i++)
        {
            char path[600], load_why[512] = "";
            Nd100Loaded loaded;
            snprintf(path, sizeof path, "%s/%s", root, bad[i]);
            FILE *f = fopen(path, "wb");
            check(f != NULL, "write the bad file");
            if (f)
            {
                if (i == 0) fputs("not a program\r\n", f);
                fclose(f);
            }
            const Nd100LoadResult lr = nd100_run_load(path, false, &loaded, load_why, sizeof load_why);
            printf("    %s: %s\n", bad[i], load_why);
            check(lr == ND100_LOAD_FAILED, "a bad :BPUN is refused");
            check(strstr(load_why, root) == NULL, "no host path in the refusal");
        }
    }

    start_registers_and_subsystem(root);
    prog_bank2_not_on_file(root);
    prog_two_bank_starts_with_ptm(root);
    prog_memory_kept(root);
    prog_one_bank_alt_page_table_keeps_ptm(root);
    prog_one_bank_keeps_two_bank_area(root);
    mon_parameters_through_alt_page_table(root);
    mon_outputs_through_alt_page_table(root);
    empty_prog(root);
    prog_page_past_file(root);
    mon_page_table_switch_told(root);
    binary_memory();
    binary_start_state();
    /* IOT 161000B-161177B as a monitor call, as SINTRAN III's level-14 handler runs it (last: its
     * stops make dumps, which the checks above count) */
    for (int m = 0; m < 2; m++)
    {
        Nd100RunResult res;
        char what[200];
        snprintf(what, sizeof what, "%s: IOT 161000B is MON 0B LEAVE: ND100_RUN_ENDED", labels[m]);
        check(run(iot_leave, (Mode)m, &res) == ND100_RUN_ENDED, what);
        snprintf(what, sizeof what, "%s: IOT 161145B is MON 145B: ND100_RUN_MON_STOP naming it", labels[m]);
        check(run(iot_unknown, (Mode)m, &res) == ND100_RUN_MON_STOP && strstr(res.text, "145") != NULL, what);
    }
    rt_two_segments();
    rt_alt_page_table();
    rt_image(); /* last: its fault writes a dump, which the dump checks above do not expect */
    debug_call_error14(root);

    pthread_mutex_lock(&g_thread.lock);
    g_thread.quit = 1;
    pthread_cond_broadcast(&g_thread.cond);
    pthread_mutex_unlock(&g_thread.lock);
    pthread_join(tid, NULL);
    nd100_run_machine_stop();

    if (chdir(cwd) != 0)
    {
        perror("chdir");
    }
    char cmd[1400];
    snprintf(cmd, sizeof cmd, "rm -rf '%s' '%s-DUMPS'", root, root);
    if (system(cmd) != 0)
    {
        fprintf(stderr, "could not remove %s\n", root);
    }
    printf("run_end: %d checks, %d failed\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
