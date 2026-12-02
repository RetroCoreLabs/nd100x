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
 * Cases 3 and 4: the monitor calls are made on a thread of the host's own (as sintranx's kernel
 * thread) and the program on another. The program waits for input: another session's call goes
 * through meanwhile; a key ends the wait and the call gives that byte; or the host sets the stop
 * flag and makes the console's wait return, and the run is ABORTED.
 * Cases 5 and 6: the same with the wait made in the handler, on the MON thread, as it was in
 * 0342132: the other session's call waits too, and the abort ends the run as "the input has
 * ended" (so the checks of 3 and 4 can fail).
 */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "nd100_run.h"
#include "cpu_protos.h"
#include <ndmon/mon_file_table.h>
#include <ndmon/mon_session.h>
#include <ndmon/mon_config.h>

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

/* ---- The host's MON thread, one job at a time --------------------------------------------- */

static struct
{
    pthread_mutex_t post; /* held by the caller of one job: two callers take turns */
    pthread_mutex_t lock;
    pthread_cond_t cond;
    void (*fn)(void *arg);
    void *arg;
    int busy;
    int quit;
} g_mon = {.post = PTHREAD_MUTEX_INITIALIZER,
           .lock = PTHREAD_MUTEX_INITIALIZER,
           .cond = PTHREAD_COND_INITIALIZER};

static void *mon_main(void *p)
{
    (void)p;
    pthread_mutex_lock(&g_mon.lock);
    for (;;)
    {
        while (!g_mon.busy && !g_mon.quit)
        {
            pthread_cond_wait(&g_mon.cond, &g_mon.lock);
        }
        if (g_mon.quit)
        {
            break;
        }
        pthread_mutex_unlock(&g_mon.lock);
        g_mon.fn(g_mon.arg);
        pthread_mutex_lock(&g_mon.lock);
        g_mon.busy = 0;
        pthread_cond_broadcast(&g_mon.cond);
    }
    pthread_mutex_unlock(&g_mon.lock);
    return NULL;
}

static void mon_run(void (*fn)(void *arg), void *arg)
{
    pthread_mutex_lock(&g_mon.post);
    pthread_mutex_lock(&g_mon.lock);
    g_mon.fn = fn;
    g_mon.arg = arg;
    g_mon.busy = 1;
    pthread_cond_broadcast(&g_mon.cond);
    while (g_mon.busy)
    {
        pthread_cond_wait(&g_mon.cond, &g_mon.lock);
    }
    pthread_mutex_unlock(&g_mon.lock);
    pthread_mutex_unlock(&g_mon.post);
}

/* 1: the wait is made on the MON thread, as before (cases 5 and 6). */
static int g_wait_on_mon_thread;

typedef struct GlueJob
{
    Nd100MonGlue *glue;
    uint16_t mon;
} GlueJob;

static void glue_job(void *arg)
{
    GlueJob *j = (GlueJob *)arg;
    nd100_mon_glue_call(j->glue, j->mon);
    if (g_wait_on_mon_thread && j->glue->wait)
    {
        /* The wait as it was before (0342132): in the handler, on the MON thread; 0 stops the
         * run by name there. */
        const int got = j->glue->wait(j->glue->wait_context);
        j->glue->wait = NULL;
        if (!got)
        {
            nd100_mon_glue_input_ended(j->glue);
        }
    }
}

static void host_handler(void *context, uint16_t mon_number)
{
    GlueJob j = {(Nd100MonGlue *)context, mon_number};
    mon_run(glue_job, &j);
}

/* ---- A terminal whose keys come from another thread ---------------------------------------- */

static struct
{
    pthread_mutex_t lock;
    pthread_cond_t cond;
    int key;     /* the byte typed and not read, -1 none */
    int woken;   /* the host ends the run: the wait returns */
    int waiting; /* 1 while the program waits */
} g_keys = {.lock = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER, .key = -1};

static int k_peek(void *ctx)
{
    (void)ctx;
    pthread_mutex_lock(&g_keys.lock);
    const int r = g_keys.key;
    pthread_mutex_unlock(&g_keys.lock);
    return r;
}

static int k_read(void *ctx)
{
    (void)ctx;
    pthread_mutex_lock(&g_keys.lock);
    const int r = g_keys.key;
    g_keys.key = -1;
    pthread_mutex_unlock(&g_keys.lock);
    return r;
}

static bool k_available(void *ctx)
{
    return k_peek(ctx) >= 0;
}

static int k_wait(void *ctx)
{
    (void)ctx;
    pthread_mutex_lock(&g_keys.lock);
    g_keys.waiting = 1;
    while (g_keys.key < 0 && !g_keys.woken)
    {
        pthread_cond_wait(&g_keys.cond, &g_keys.lock);
    }
    g_keys.waiting = 0;
    const int r = g_keys.key >= 0;
    pthread_mutex_unlock(&g_keys.lock);
    return r;
}

static ConsoleIO g_keys_console = {.read_char = k_read, .write_char = tc_write,
                                   .char_available = k_available, .peek_char = k_peek,
                                   .wait_for_input = k_wait};

static int g_run_done;
static int g_other_done;
static volatile int g_stop;
static MonSession g_session;
static MonSession g_other;
static const char *g_prog;
static Nd100RunResult g_res;
static Nd100RunEnd g_end;

static void *run_main(void *p)
{
    (void)p;
    Nd100MonGlue glue;
    memset(&glue, 0, sizeof glue);
    glue.session = &g_session;
    glue.collect_stop = 1;
    Nd100RunRequest req;
    memset(&req, 0, sizeof req);
    req.session = &g_session;
    req.stop_flag = &g_stop;
    req.mon_handler = host_handler;
    req.mon_context = &glue;
    req.mon_glue = &glue;
    char why[512];
    g_end = nd100_run_program(&req, g_prog, &g_res, why, sizeof why);
    __atomic_store_n(&g_run_done, 1, __ATOMIC_RELEASE);
    return NULL;
}

static void session_job(void *arg)
{
    mon_session_init((MonSession *)arg);
}

static void other_job(void *arg)
{
    MonSession *const before = mon_session_serve((MonSession *)arg);
    mon_set_command_buffer("X");
    (void)mon_session_serve(before);
}

static void *other_main(void *p)
{
    (void)p;
    mon_run(other_job, &g_other);
    __atomic_store_n(&g_other_done, 1, __ATOMIC_RELEASE);
    return NULL;
}

/* At most 5 s for a flag another thread sets. */
static int wait_done(const int *flag)
{
    for (int i = 0; i < 500; i++)
    {
        if (__atomic_load_n(flag, __ATOMIC_ACQUIRE))
        {
            return 1;
        }
        usleep(10000);
    }
    return 0;
}

static int program_waits(void)
{
    for (int i = 0; i < 500; i++)
    {
        pthread_mutex_lock(&g_keys.lock);
        const int w = g_keys.waiting;
        pthread_mutex_unlock(&g_keys.lock);
        if (w)
        {
            return 1;
        }
        usleep(10000);
    }
    return 0;
}

static void wait_case(const char *prog, int abort_it, int on_mon_thread)
{
    printf("-- MON thread, the program waits%s; %s\n", on_mon_thread ? " on the MON thread" : "",
           abort_it ? "the host ends the run" : "a key comes");
    g_wait_on_mon_thread = on_mon_thread;
    g_run_done = g_other_done = 0;
    g_stop = 0;
    g_prog = prog;
    g_keys.key = -1;
    g_keys.woken = 0;
    mon_run(session_job, &g_session);
    mon_run(session_job, &g_other);
    g_session.console = &g_keys_console;
    pthread_t run_tid, other_tid;
    pthread_create(&run_tid, NULL, run_main, NULL);
    check(program_waits(), "the program waits for input");
    pthread_create(&other_tid, NULL, other_main, NULL);
    if (on_mon_thread)
    {
        check(!wait_done(&g_other_done), "another session's call does not go through: the check can fail");
    }
    else
    {
        check(wait_done(&g_other_done), "another session's call goes through meanwhile");
    }
    if (abort_it)
    {
        __atomic_store_n(&g_stop, 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_lock(&g_keys.lock);
    if (abort_it)
    {
        g_keys.woken = 1;
    }
    else
    {
        g_keys.key = 'A';
    }
    pthread_cond_broadcast(&g_keys.cond);
    pthread_mutex_unlock(&g_keys.lock);
    const int done = wait_done(&g_run_done);
    check(done, "the run ends within 5 s");
    if (!done)
    {
        /* let a run that did not end go, for the join */
        __atomic_store_n(&g_stop, 1, __ATOMIC_RELEASE);
        pthread_mutex_lock(&g_keys.lock);
        g_keys.woken = 1;
        pthread_cond_broadcast(&g_keys.cond);
        pthread_mutex_unlock(&g_keys.lock);
    }
    pthread_join(run_tid, NULL);
    pthread_join(other_tid, NULL);
    if (abort_it && on_mon_thread)
    {
        check(g_end == ND100_RUN_MON_STOP && strstr(g_res.text, "input has ended") != NULL,
              "the abort is not seen, the run stops with \"the input has ended\": the check can fail");
    }
    else if (abort_it)
    {
        check(g_end == ND100_RUN_ABORTED, "the run is ABORTED");
    }
    else
    {
        check(g_end == ND100_RUN_ENDED, "the run ends with MON 0B");
        check((gA & 0177u) == 'A', "A holds the byte typed ('A')");
    }
    g_session.console = NULL;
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

    {
        pthread_t mon_tid;
        pthread_create(&mon_tid, NULL, mon_main, NULL);
        wait_case(prog, 0, 0);
        wait_case(prog, 1, 0);
        wait_case(prog, 0, 1);
        wait_case(prog, 1, 1);
        pthread_mutex_lock(&g_mon.lock);
        g_mon.quit = 1;
        pthread_cond_broadcast(&g_mon.cond);
        pthread_mutex_unlock(&g_mon.lock);
        pthread_join(mon_tid, NULL);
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
