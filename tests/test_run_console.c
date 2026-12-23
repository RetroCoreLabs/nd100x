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
 * The cases after them: MON 175B, which the host carries out (mon_nd100_set_host_call), waits for
 * something of its own, not for typed input (ndmonlib mon_wait.h).
 */
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "nd100_run.h"
#include "cpu_protos.h"
#include <ndmon/mon_file_table.h>
#include <ndmon/mon_session.h>
#include <ndmon/mon_calling.h>
#include <ndmon/mon_config.h>
#include <ndmon/mon_wait.h>
#include <ndmon/mon_nd500_state.h>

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
    int stop_after;    /* tick count at which the run is stopped (stop_flag); 0: never */
    volatile int *stop;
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

/* What the programs wrote to the console (the echo), for the end-of-program cases. */
static char g_out[256];
static size_t g_out_n;

static void tc_write(void *ctx, int ch)
{
    (void)ctx;
    if (g_out_n < sizeof g_out - 1u)
    {
        g_out[g_out_n++] = (char)(ch & 0177);
        g_out[g_out_n] = '\0';
    }
}

static void tick(void *host)
{
    TestConsole *c = (TestConsole *)host;
    c->ticks++;
    if (c->stop_after && c->ticks == c->stop_after && c->stop)
    {
        *c->stop = 1;
    }
    if (c->release_after && c->ticks == c->release_after)
    {
        c->bytes = "A\r";
        c->len = 2;
        c->pos = 0;
    }
}

/* A run in session s, which is kept as it is (not made new): two programs one after the other. */
static Nd100RunEnd run_in(MonSession *s, const char *path, TestConsole *tc, Nd100RunResult *res)
{
    ConsoleIO con;
    memset(&con, 0, sizeof con);
    con.context = tc;
    con.read_char = tc_read;
    con.write_char = tc_write;
    con.char_available = tc_available;
    con.peek_char = tc_peek;
    con.peek_waiting = tc_peek_waiting;
    con.wait_for_input = tc_wait;
    s->console = &con;
    Nd100RunRequest req;
    memset(&req, 0, sizeof req);
    req.session = s;
    req.tick = tick;
    req.host = tc;
    volatile int stop = 0;
    req.stop_flag = &stop;
    tc->stop = &stop;
    char why[512];
    const Nd100RunEnd end = nd100_run_program(&req, path, res, why, sizeof why);
    s->console = NULL;
    tc->stop = NULL;
    return end;
}

/* nd-lang docs/measurements/terminal-settings-program-end-2026-12-07.md (lane 2):
 * - ECHA, then ECHB: 3B -1 on device 1 and 0B; the next program's 1B echoes the key (case 1a);
 * - WAIT1: ESCAPE while 1B waits prints USER BREAK AT and the address of the MON 1 (case 4): a
 *   user break, not a stop, and no dump. */
static void program_end_cases(const char *root)
{
    char echa[600], echb[600], wait1[600];
    snprintf(echa, sizeof echa, "%s/ECHA.BPUN", root);
    snprintf(echb, sizeof echb, "%s/ECHB.BPUN", root);
    snprintf(wait1, sizeof wait1, "%s/WAIT1.BPUN", root);
    /* SAT 1; LDA 1006B (-1); MON 3; MON 0; 0; 0; 177777B */
    static const uint16_t a_words[] = {0171001, 0044005, 0153003, 0153000, 0, 0, 0177777};
    /* SAT 1; MON 1; MON 0; MON 0 */
    static const uint16_t b_words[] = {0171001, 0153001, 0153000, 0153000};
    /* SAT 1; MON 1; JMP *+1; MON 0 (the probe WAIT1: MON 1 at word 1) */
    static const uint16_t w_words[] = {0171001, 0153001, 0124001, 0153000};
    make_bpun(echa, a_words, 7);
    make_bpun(echb, b_words, 4);
    make_bpun(wait1, w_words, 4);

    static MonSession s;
    mon_session_init(&s);
    TestConsole tc;
    Nd100RunResult res;
    memset(&tc, 0, sizeof tc);
    check(run_in(&s, echa, &tc, &res) == ND100_RUN_ENDED, "ECHA: 3B -1, then MON 0B");
    memset(&tc, 0, sizeof tc);
    tc.bytes = "Q";
    tc.len = 1;
    g_out_n = 0;
    g_out[0] = '\0';
    check(run_in(&s, echb, &tc, &res) == ND100_RUN_ENDED && (gA & 0177u) == 'Q', "ECHB: 1B reads Q");
    check(strchr(g_out, 'Q') != NULL, "ECHB after ECHA: Q is echoed (the echo strategy did not outlive ECHA)");

    memset(&tc, 0, sizeof tc);
    tc.bytes = "\033";
    tc.len = 1;
    const Nd100RunEnd end = run_in(&s, wait1, &tc, &res);
    check(end == ND100_RUN_USER_BREAK, "WAIT1 and ESCAPE: a user break");
    check(res.at == 01001u, "WAIT1 and ESCAPE: at the MON 1 (001001B)");
    check(res.dump.name[0] == '\0' && res.dump.why[0] == '\0', "WAIT1 and ESCAPE: no dump, and none tried");
}

/* ESCAPE into the handler 300B set (ndmonlib BUGS.md M84; nd-lang docs/measurements/
 * user-escape-nd100-2026-12-07.md, lane 2): ESCAPE in 1B (probe EUSLA) and in 267B (probe EUSLB) went
 * on at the handler with A 4, T 4214B, X the handler, L 177777B; the call did not come back. Here the
 * handler is a MON 0, so the registers at the end are the ones it was given; the path where the call
 * came back loads A 77B first. */
static void escape_handler_cases(const char *root)
{
    char h1[600], h267[600];
    snprintf(h1, sizeof h1, "%s/ESCH1.BPUN", root);
    snprintf(h267, sizeof h267, "%s/ESCH2.BPUN", root);
    /* 1000 LDA 1007; MON 300; JMP *+1; SAT 1; MON 1; SAA 77; MON 0; 1010 (the handler); MON 0 */
    static const uint16_t w1[] = {0044007, 0153300, 0124001, 0171001, 0153001, 0170477, 0153000, 01010, 0153000};
    /* 1000 LDA 1012; MON 300; JMP *+1; LDA 1014 (the list); MON 267; SAA 77; MON 0; 0; 0; 0;
     * 1012 1013 (the handler); MON 0; 1015; 1017; 1020; 5670B; 1 (3000 units of 20 ms) */
    static const uint16_t w2[] = {0044012, 0153300, 0124001, 0044011, 0153267, 0170477, 0153000, 0, 0, 0,
                                  01013,   0153000, 01015,   01017,   01020,   05670,   1};
    make_bpun(h1, w1, (uint16_t)(sizeof w1 / sizeof w1[0]));
    make_bpun(h267, w2, (uint16_t)(sizeof w2 / sizeof w2[0]));

    static MonSession s;
    TestConsole tc;
    Nd100RunResult res;
    mon_session_init(&s);
    memset(&tc, 0, sizeof tc);
    tc.bytes = "\033";
    tc.len = 1;
    Nd100RunEnd end = run_in(&s, h1, &tc, &res);
    check(end == ND100_RUN_ENDED && gA == 4u && gT == 04214u && gX == 01010u && gL == 0177777u,
          "ESCAPE in 1B with a 300B handler: on at the handler, A 4 T 4214B X 1010B L 177777B");

    mon_session_init(&s);
    memset(&tc, 0, sizeof tc);
    tc.bytes = "\033";
    tc.len = 1;
    end = run_in(&s, h267, &tc, &res);
    check(end == ND100_RUN_ENDED && gA == 4u && gT == 04214u && gX == 01013u && gL == 0177777u,
          "ESCAPE in 267B with a 300B handler: on at the handler, A 4 T 4214B X 1013B L 177777B");

    /* The program computes, in no call (nd-lang probes EUSLE and LOCFF on lane 2): ESCAPE with a 300B handler
     * and the LOCAL character (0 on terminal 1) with a 276B handler went on at the handler with the same
     * registers. 1000 LDA 1004; MON 300 (276); JMP *+1; 1003 JMP * (the program computes); 1005 (the
     * handler); MON 0. Without the handler the run is stopped after 2000 slices. */
    char hc[600], hl[600];
    snprintf(hc, sizeof hc, "%s/ESCH3.BPUN", root);
    snprintf(hl, sizeof hl, "%s/LOCH1.BPUN", root);
    static const uint16_t wc[] = {0044004, 0153300, 0124001, 0124000, 01005, 0153000};
    static const uint16_t wl[] = {0044004, 0153276, 0124001, 0124000, 01005, 0153000};
    make_bpun(hc, wc, (uint16_t)(sizeof wc / sizeof wc[0]));
    make_bpun(hl, wl, (uint16_t)(sizeof wl / sizeof wl[0]));
    mon_session_init(&s);
    memset(&tc, 0, sizeof tc);
    tc.bytes = "\033";
    tc.len = 1;
    tc.stop_after = 2000;
    end = run_in(&s, hc, &tc, &res);
    check(end == ND100_RUN_ENDED && gA == 4u && gT == 04214u && gX == 01005u && gL == 0177777u,
          "ESCAPE while computing with a 300B handler: on at the handler, A 4 T 4214B X 1005B L 177777B (EUSLE)");
    mon_session_init(&s);
    memset(&tc, 0, sizeof tc);
    tc.bytes = "\0";
    tc.len = 1;
    tc.stop_after = 2000;
    end = run_in(&s, hl, &tc, &res);
    check(end == ND100_RUN_ENDED && gA == 4u && gT == 04214u && gX == 01005u && gL == 0177777u,
          "LOCAL while computing with a 276B handler: on at the handler, A 4 T 4214B X 1005B L 177777B (LOCFF)");
}

/* ESC after 60B 15B set the ESC restart address (ndmonlib BUGS.md M190, mon_nd500_escape_break_stop): SINTRAN goes
 * on in the program at the address with the registers of its last 60B call, B among them (lane B 2026-12-23, write
 * watch on the record, WSL ~/laneB-keep/qmonjrec). The run library sets B from MonContext.escape_b, so ndmonlib is
 * told the host can (escape_b_host); without that the restart stops by name. Both ways an ESC is seen: while 1B
 * waits, and while the program computes in no call (ndmonlib 15189c8, probe MR15E on lane 2; the run library's
 * poll after each slice). B is 55B at the 60B call and 66B after it, so a B that is left as it was fails. The 60B
 * list: the function word's address, the first parameter's address (the restart address), no second parameter. */
static void escape_restart_cases(const char *root)
{
    char hc[600], hw[600];
    snprintf(hc, sizeof hc, "%s/ESCR1.BPUN", root);
    snprintf(hw, sizeof hw, "%s/ESCR2.BPUN", root);
    /* 1000 SAB 55; LDA 1011; MON 60; JMP *+1; SAB 66; 1005 JMP * (computes); 1006 MON 0 (the restart); 0; 0;
     * 1011 1012 (the list); 1015 (function); 1006 (restart); 0; 1015 15B */
    static const uint16_t wc[] = {0170055, 0044010, 0153060, 0124001, 0170066, 0124000, 0153000,
                                  0,       0,       01012,   01015,   01006,   0,       015};
    make_bpun(hc, wc, (uint16_t)(sizeof wc / sizeof wc[0]));
    /* 1000 SAB 55; LDA 1012; MON 60; JMP *+1; SAB 66; SAT 1; MON 1; SAA 77; MON 0; 1011 MON 0 (the restart);
     * 1012 1013 (the list); 1016 (function); 1011 (restart); 0; 1016 15B */
    static const uint16_t ww[] = {0170055, 0044011, 0153060, 0124001, 0170066,
                                  0171001, 0153001, 0170477, 0153000, 0153000,
                                  01013,   01016,   01011,   0,       015};
    make_bpun(hw, ww, (uint16_t)(sizeof ww / sizeof ww[0]));

    static MonSession s;
    TestConsole tc;
    Nd100RunResult res;
    mon_nd500_forget();
    mon_session_init(&s);
    memset(&tc, 0, sizeof tc);
    tc.bytes = "\033";
    tc.len = 1;
    Nd100RunEnd end = run_in(&s, hw, &tc, &res);
    check(end == ND100_RUN_ENDED && gB == 055u && gA != 077u,
          "ESC in 1B after 60B 15B: on at the restart address with B of the last 60B (55B)");

    mon_nd500_forget();
    mon_session_init(&s);
    memset(&tc, 0, sizeof tc);
    tc.bytes = "\033";
    tc.len = 1;
    tc.stop_after = 2000; /* a run that stays in its loop is stopped, and fails the check */
    end = run_in(&s, hc, &tc, &res);
    check(end == ND100_RUN_ENDED && gB == 055u && gPC != 0u,
          "ESC while computing after 60B 15B: on at the restart address with B of the last 60B "
          "(55B)");
    mon_nd500_forget();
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

static int g_give_glue = 1;   /* 0: the host handler's glue is not given to the run */
static char g_glue_text[300]; /* the stop text of the last run's glue */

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
    req.mon_glue = g_give_glue ? &glue : NULL;
    char why[512];
    g_end = nd100_run_program(&req, g_prog, &g_res, why, sizeof why);
    snprintf(g_glue_text, sizeof g_glue_text, "%.*s", (int)sizeof g_glue_text - 1, glue.stop_text);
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
        check(g_end == ND100_RUN_INPUT_ENDED && strstr(g_res.text, "input has ended") != NULL,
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

/* ---- A call that waits for something of its own (ndmonlib mon_wait.h) ----------------------- */

#define OWN_MAX 8

static struct Own
{
    pthread_mutex_t lock;
    pthread_cond_t cond;
    uint64_t counter; /* moved by every event and every abort */
    int events;
    int waits;        /* waits begun */
    int waiting;
    int wait_on_mon;  /* waits made on the MON thread */
    /* how the test call behaves */
    int64_t limit_ms;
    int post_after_look;  /* an event comes between the first look and its wait */
    int abort_after_look; /* the host aborts there */
    int abort_in_wait;    /* the host aborts after the run library's look at the stop flag */
    int answer_aborted;   /* the wait itself answers MON_WAIT_ABORTED */
    volatile int *stop;
    /* what each entry of the call saw */
    int entries;
    int retry[OWN_MAX];
    int result[OWN_MAX];
    int64_t left[OWN_MAX];
    pthread_t mon_thread;
} g_own = {.lock = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER};

/* An event (or an abort, or nothing at all) from any thread. */
static void own_move(int event)
{
    pthread_mutex_lock(&g_own.lock);
    g_own.events += event;
    g_own.counter++;
    pthread_cond_broadcast(&g_own.cond);
    pthread_mutex_unlock(&g_own.lock);
}

static void own_abort(void)
{
    __atomic_store_n(g_own.stop, 1, __ATOMIC_RELEASE);
    own_move(0);
}

static MonWaitResult own_wait(void *context, uint64_t ticket, int64_t timeout_ms)
{
    struct Own *o = (struct Own *)context;
    struct timespec until;
    MonWaitResult r = MON_WAIT_WOKEN;
    if (o->abort_in_wait)
    {
        own_abort();
    }
    clock_gettime(CLOCK_REALTIME, &until);
    if (timeout_ms > 0)
    {
        until.tv_sec += timeout_ms / 1000;
        until.tv_nsec += (timeout_ms % 1000) * 1000000;
        if (until.tv_nsec >= 1000000000)
        {
            until.tv_sec++;
            until.tv_nsec -= 1000000000;
        }
    }
    pthread_mutex_lock(&o->lock);
    o->waits++;
    if (pthread_equal(pthread_self(), o->mon_thread))
    {
        o->wait_on_mon++;
    }
    o->waiting = 1;
    while (o->counter == ticket && r == MON_WAIT_WOKEN)
    {
        if (timeout_ms < 0)
        {
            pthread_cond_wait(&o->cond, &o->lock);
        }
        else if (pthread_cond_timedwait(&o->cond, &o->lock, &until) == ETIMEDOUT)
        {
            r = MON_WAIT_TIMEOUT;
        }
    }
    o->waiting = 0;
    if (o->answer_aborted)
    {
        r = MON_WAIT_ABORTED;
    }
    pthread_mutex_unlock(&o->lock);
    return r;
}

/* The call, on the MON thread. 1: answer it now. */
static int own_call(MonContext *ctx)
{
    struct Own *o = &g_own;
    pthread_mutex_lock(&o->lock);
    o->mon_thread = pthread_self();
    const int n = o->entries++;
    if (n < OWN_MAX)
    {
        o->retry[n] = ctx->wait_retry;
        o->result[n] = (int)ctx->wait_result;
        o->left[n] = ctx->wait_left_ms;
    }
    if (o->events > 0)
    {
        o->events--;
        pthread_mutex_unlock(&o->lock);
        return 1;
    }
    MonCallWait w = {own_wait, o, o->counter, "a test event", ctx->wait_retry ? ctx->wait_left_ms : o->limit_ms};
    pthread_mutex_unlock(&o->lock);
    if (ctx->wait_retry && ctx->wait_result == MON_WAIT_TIMEOUT)
    {
        return 1;
    }
    if (n == 0 && o->post_after_look)
    {
        own_move(1);
    }
    if (n == 0 && o->abort_after_look)
    {
        own_abort();
    }
    mon_request_wait(ctx, &w);
    return 0;
}

/* 1 once `nth` waits have begun and one goes on, 0 after 5 s. */
static int own_waits(int nth)
{
    for (int i = 0; i < 500; i++)
    {
        pthread_mutex_lock(&g_own.lock);
        const int ok = g_own.waiting && g_own.waits >= nth;
        pthread_mutex_unlock(&g_own.lock);
        if (ok)
        {
            return 1;
        }
        usleep(10000);
    }
    return 0;
}

static void own_reset(void)
{
    pthread_mutex_lock(&g_own.lock);
    g_own.events = g_own.waits = g_own.waiting = g_own.wait_on_mon = g_own.entries = 0;
    g_own.limit_ms = -1;
    g_own.post_after_look = g_own.abort_after_look = g_own.abort_in_wait = g_own.answer_aborted = 0;
    memset(g_own.retry, 0, sizeof g_own.retry);
    memset(g_own.result, 0, sizeof g_own.result);
    memset(g_own.left, 0, sizeof g_own.left);
    pthread_mutex_unlock(&g_own.lock);
}

static MonResult own_175B(MonContext *ctx, MonNd100 *c)
{
    if (own_call(ctx))
    {
        c->skip = 1;
    }
    return MON_SUCCESS;
}

static void own_register_job(void *arg)
{
    *(int *)arg = mon_nd100_set_host_call(0175, own_175B);
}

#define END g_end
#define RUN_ENDED ND100_RUN_ENDED
#define RUN_ABORTED ND100_RUN_ABORTED
#define RUN_MON_STOP ND100_RUN_MON_STOP
#define OWN1 own1
#define OWN2 own2

static pthread_t g_own_tid;

static void own_start(const char *prog, int give_glue)
{
    g_run_done = 0;
    g_stop = 0;
    g_own.stop = &g_stop;
    g_prog = prog;
    g_give_glue = give_glue;
    pthread_create(&g_own_tid, NULL, run_main, NULL);
}

static void own_join(void)
{
    const int done = wait_done(&g_run_done);
    check(done, "the run ends within 5 s");
    if (!done)
    {
        own_abort(); /* let it go, for the join */
        pthread_mutex_lock(&g_keys.lock);
        g_keys.woken = 1;
        pthread_cond_broadcast(&g_keys.cond);
        pthread_mutex_unlock(&g_keys.lock);
    }
    pthread_join(g_own_tid, NULL);
    g_give_glue = 1;
}

static void own_other_session(void)
{
    pthread_t other;
    g_other_done = 0;
    pthread_create(&other, NULL, other_main, NULL);
    check(wait_done(&g_other_done), "another session's call goes through meanwhile");
    pthread_join(other, NULL);
}

static void own_type(void)
{
    pthread_mutex_lock(&g_keys.lock);
    g_keys.key = 'A';
    pthread_mutex_unlock(&g_keys.lock);
}

static void own_wait_cases(const char *root)
{
    char own1[700], own2[700];
    snprintf(own1, sizeof own1, "%s/OWN1.BPUN", root);
    snprintf(own2, sizeof own2, "%s/OWN2.BPUN", root);
    /* MON 175B, MON 0B (P+1), MON 0B (P+2); and two calls, each with MON 0B at P+1 */
    static const uint16_t w1[] = {0153175, 0153000, 0153000};
    static const uint16_t w2[] = {0153175, 0153000, 0153175, 0153000, 0153000};
    make_bpun(own1, w1, 3);
    make_bpun(own2, w2, 5);
    int taken = -1;
    mon_run(own_register_job, &taken);
    check(taken == 0, "175B registered for ND-100 programs");
    g_keys.key = -1;
    g_keys.woken = 0;
    mon_run(session_job, &g_session);
    mon_run(session_job, &g_other);
    g_session.console = &g_keys_console;

    printf("-- a call's own wait: an event comes from another thread\n");
    own_reset();
    own_start(OWN1, 1);
    check(own_waits(1), "the program waits");
    own_other_session();
    own_move(1);
    own_join();
    check(END == RUN_ENDED && g_own.entries == 2, "the call is made again once and the program ends");
    check(g_own.retry[0] == 0 && g_own.retry[1] == 1 && g_own.result[1] == MON_WAIT_WOKEN && g_own.left[1] == -1,
          "the second entry is told it is a retry: woken, no time limit");
    check(g_own.wait_on_mon == 0, "the wait was not made on the MON thread");

    printf("-- an event between the look and the wait\n");
    own_reset();
    g_own.post_after_look = 1;
    own_start(OWN1, 1);
    own_join();
    check(END == RUN_ENDED && g_own.entries == 2, "it is not lost");

    printf("-- typed bytes wait while the call waits for something else\n");
    own_reset();
    own_type();
    own_start(OWN1, 1);
    check(own_waits(1), "the program waits");
    usleep(100000);
    check(g_own.entries == 1, "the call is not made again for them");
    own_move(1);
    own_join();
    check(END == RUN_ENDED && g_own.entries == 2, "the program ends after the event");

    printf("-- a time limit\n");
    own_reset();
    g_own.limit_ms = 30;
    own_start(OWN1, 1);
    own_join();
    check(END == RUN_ENDED && g_own.entries == 2 && g_own.result[1] == MON_WAIT_TIMEOUT && g_own.left[1] == 0,
          "the second entry is told the time limit passed");

    printf("-- a wake with nothing to take, with a time limit\n");
    own_reset();
    g_own.limit_ms = 4000;
    own_start(OWN1, 1);
    check(own_waits(1), "the program waits");
    usleep(50000);
    own_move(0);
    check(own_waits(2), "the program waits again");
    own_move(1);
    own_join();
    check(END == RUN_ENDED && g_own.entries == 3 && g_own.retry[2] == 1, "three entries");
    check(g_own.left[1] > 0 && g_own.left[1] <= 3950 && g_own.left[2] <= g_own.left[1],
          "what is left of the limit goes down");

    printf("-- the host aborts while the program waits\n");
    own_reset();
    own_start(OWN1, 1);
    check(own_waits(1), "the program waits");
    own_abort();
    own_join();
    check(END == RUN_ABORTED && g_own.entries == 1, "ABORTED, the call is not made again");

    printf("-- the host aborts while the program waits, with a time limit\n");
    own_reset();
    g_own.limit_ms = 60000;
    own_start(OWN1, 1);
    check(own_waits(1), "the program waits");
    own_abort();
    own_join();
    check(END == RUN_ABORTED && g_own.entries == 1, "ABORTED well before the limit");

    printf("-- the host aborts between the look and the wait\n");
    own_reset();
    g_own.abort_after_look = 1;
    own_start(OWN1, 1);
    own_join();
    check(END == RUN_ABORTED && g_own.entries == 1 && g_own.waits == 0, "ABORTED, no wait is made");

    printf("-- the host aborts after the run library looked at the stop flag\n");
    own_reset();
    g_own.abort_in_wait = 1;
    own_start(OWN1, 1);
    own_join();
    check(END == RUN_ABORTED && g_own.entries == 1, "ABORTED: the wake is not lost");

    printf("-- the wait answers that the run is aborted\n");
    own_reset();
    g_own.answer_aborted = 1;
    own_start(OWN1, 1);
    check(own_waits(1), "the program waits");
    own_move(0);
    own_join();
    check(END == RUN_ABORTED && g_own.entries == 1, "ABORTED with no stop flag");

    printf("-- two calls, one after the other\n");
    own_reset();
    own_start(OWN2, 1);
    check(own_waits(1), "the first waits");
    own_move(1);
    check(own_waits(2), "the second waits");
    own_move(1);
    own_join();
    check(END == RUN_ENDED && g_own.entries == 4 && g_own.retry[1] == 1 && g_own.retry[2] == 0 &&
              g_own.retry[3] == 1,
          "the second call starts with no mark");

    printf("-- a host handler whose glue was not given to the run\n");
    own_reset();
    own_start(OWN1, 0);
    own_join();
    check(END == RUN_MON_STOP && g_own.entries == 1 && strstr(g_glue_text, "no run library") != NULL,
          "the call stops the program by name");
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
        check(end == ND100_RUN_INPUT_ENDED && strstr(res.text, "input has ended") != NULL,
              "session console that can wait, and no byte can come: the run stops, \"the input has ended\"");
    }
    program_end_cases(root);
    escape_handler_cases(root);
    escape_restart_cases(root);

    {
        pthread_t mon_tid;
        pthread_create(&mon_tid, NULL, mon_main, NULL);
        wait_case(prog, 0, 0);
        wait_case(prog, 1, 0);
        wait_case(prog, 0, 1);
        wait_case(prog, 1, 1);
        own_wait_cases(root);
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
