/*
 * test_run_console.c - a program run through nd100_run_execute in a session of its own reads
 * its terminal input from that session's console (src/ndmon/nd100x_ndmon.c, the input wait).
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * sintranx runs each program with Nd100RunRequest.session set to a MonSession whose console is
 * that terminal's window; the nd100x shell's own console (nd100x_ndmon_set_input) is not set.
 * The input wait used to ask only the shell's console, so every program stopped at its first
 * 1B with "this shell has no terminal input" (sintranx BUGS S11).
 *
 * The program, a :BPUN at 001000B:
 *     171001B   SAT 1         T = 1, the own terminal
 *     153001B   MON 1B        InByte: A = the byte; P+1 on an error, P+2 with the byte
 *     153000B   MON 0B        LEAVE (the error return)
 *     153000B   MON 0B        LEAVE
 * Case 1: the console has no byte at the first 1B; "A" CR arrive in the host's work between
 * slices (tick). The run must end (MON 0B) with 'A' in A.
 * Case 2: the console has no byte and blocks for one (wait_for_input), which answers 0: no
 * byte can come any more. The run stops by name, "the input has ended". (A console whose
 * line_gone answers true is not this case: ndmonlib's 1B gives 316B at once, no wait.)
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "nd100_run.h"
#include "cpu_protos.h"
#include <ndmon/mon_file_table.h>
#include <ndmon/mon_session.h>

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

static void put_be16(FILE *f, uint16_t v)
{
    fputc((v >> 8) & 0xFF, f);
    fputc(v & 0xFF, f);
}

/* A :BPUN at 001000B that starts there (the form of test_run_end.c, n words). */
static void make_bpun(const char *path, const uint16_t *words, uint16_t n)
{
    static const char pre[] = "\r\n001000/146101\r\n134021\r\n000001";
    FILE *f = fopen(path, "wb");
    fwrite(pre, 1, sizeof pre - 1, f);
    fputc('!', f);
    put_be16(f, 01000);
    put_be16(f, n);
    uint16_t sum = 0;
    for (uint16_t i = 0; i < n; i++)
    {
        put_be16(f, words[i]);
        sum = (uint16_t)(sum + words[i]);
    }
    put_be16(f, sum);
    put_be16(f, 0); /* action 0: start at once */
    fclose(f);
}

/* ---- The session's console: bytes are released by the tick ------------------------------ */

typedef struct TestConsole
{
    const char *bytes; /* released bytes, read from pos */
    size_t len;
    size_t pos;
    int can_wait;      /* 1: the console has wait_for_input, which answers 0 */
    int ticks;
    int release_after; /* tick count at which "A\r" arrives; 0: never */
} TestConsole;

static int tc_read(void *ctx)
{
    TestConsole *c = (TestConsole *)ctx;
    return c->pos < c->len ? (unsigned char)c->bytes[c->pos++] : -1;
}

static bool tc_available(void *ctx)
{
    TestConsole *c = (TestConsole *)ctx;
    return c->pos < c->len;
}

static int tc_peek(void *ctx)
{
    TestConsole *c = (TestConsole *)ctx;
    return c->pos < c->len ? (unsigned char)c->bytes[c->pos] : -1;
}

static size_t tc_peek_waiting(void *ctx, uint8_t *out, size_t max)
{
    TestConsole *c = (TestConsole *)ctx;
    const size_t n = c->len - c->pos;
    for (size_t i = 0; i < n && i < max; i++)
    {
        out[i] = (uint8_t)c->bytes[c->pos + i];
    }
    return n;
}

static int tc_wait(void *ctx)
{
    (void)ctx;
    return 0; /* no byte can come any more */
}

static void tc_write(void *ctx, int ch)
{
    (void)ctx;
    (void)ch;
}

static void tick(void *host)
{
    TestConsole *c = (TestConsole *)host;
    c->ticks++;
    if (c->release_after && c->ticks == c->release_after)
    {
        c->bytes = "A\r";
        c->len = 2;
        c->pos = 0;
    }
}

static Nd100RunEnd run(const char *path, TestConsole *tc, Nd100RunResult *res)
{
    ConsoleIO con;
    memset(&con, 0, sizeof con);
    con.context = tc;
    con.read_char = tc_read;
    con.write_char = tc_write;
    con.char_available = tc_available;
    con.peek_char = tc_peek;
    con.peek_waiting = tc_peek_waiting;
    if (tc->can_wait)
    {
        con.wait_for_input = tc_wait;
    }

    static MonSession s;
    mon_session_init(&s);
    s.console = &con;

    Nd100RunRequest req;
    memset(&req, 0, sizeof req);
    req.session = &s;
    req.tick = tick;
    req.host = tc;
    volatile int stop = 0;
    req.stop_flag = &stop;
    char why[512];
    const Nd100RunEnd end = nd100_run_program(&req, path, res, why, sizeof why);
    s.console = NULL;
    return end;
}

int main(void)
{
    char root[] = "/tmp/nd100x-runcon-XXXXXX";
    if (!mkdtemp(root))
    {
        perror("mkdtemp");
        return 1;
    }
    char prog[600];
    snprintf(prog, sizeof prog, "%s/INBT.BPUN", root);
    static const uint16_t words[] = {0171001, 0153001, 0153000, 0153000};
    make_bpun(prog, words, 4);

    Nd100MachineSettings ms;
    char why[256];
    nd100_run_machine_defaults(&ms);
    if (nd100_run_machine_start(&ms, why, sizeof why) != 0)
    {
        printf("machine start failed: %s\n", why);
        return 1;
    }
    char cwd[600];
    if (!getcwd(cwd, sizeof cwd) || chdir(root) != 0)
    {
        perror("chdir");
        return 1;
    }
    /* No write side and no nd100x_ndmon_set_input: the shell's own console has no input,
     * as in sintranx. */
    nd100x_ndmon_enable(NULL, NULL, root, "SYSTEM");

    {
        TestConsole tc;
        memset(&tc, 0, sizeof tc);
        tc.release_after = 3;
        Nd100RunResult res;
        const Nd100RunEnd end = run(prog, &tc, &res);
        if (end != ND100_RUN_ENDED)
        {
            printf("  stop text: %s\n", res.text);
        }
        check(end == ND100_RUN_ENDED, "session console: the program reads its byte and ends with MON 0B");
        check((gA & 0177u) == 'A', "session console: A holds the byte typed ('A')");
    }
    {
        TestConsole tc;
        memset(&tc, 0, sizeof tc);
        tc.can_wait = 1;
        Nd100RunResult res;
        const Nd100RunEnd end = run(prog, &tc, &res);
        check(end == ND100_RUN_MON_STOP && strstr(res.text, "input has ended") != NULL,
              "session console that can wait, and no byte can come: the run stops, \"the input has ended\"");
    }

    nd100_run_machine_stop();
    if (chdir(cwd) != 0)
    {
        perror("chdir");
    }
    char cmd[700];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", root);
    if (system(cmd) != 0)
    {
        fprintf(stderr, "could not remove %s\n", root);
    }
    printf("run_console: %d checks, %d failed\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
