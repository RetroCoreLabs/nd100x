/*
 * test_run_many.c - several ND-100 programs at a time, each on a CPU and a thread of its own
 * (ND100X_CPU_LOCAL; docs/RUN-PROGRAM-LIBRARY.md). Built by tests/run_many/CMakeLists.txt, with
 * ThreadSanitizer too.
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * The host is made as sintranx is: one thread makes every monitor call, in turn (host_mon_thread);
 * each program has a session, a CPU and a thread.
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <ndmon/mon.h>
#include <ndmon/mon_config.h>
#include <ndmon/mon_file_table.h>
#include <ndmon/mon_session.h>

#include "nd100_run.h"
#include "cpu_protos.h"

#ifdef TEST_DEBUGGER
#include <dap_server.h>
#include <dap_server_cmds.h>

#include "debugger.h"
#endif

static int g_checks, g_fails;

static void check(int ok, const char *what)
{
    g_checks++;
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
    {
        g_fails++;
    }
}

/* ---- The host's MON thread ---- */

typedef struct Job
{
    int (*fn)(void *arg);
    void *arg;
    int res;
    int done;
    struct Job *next;
} Job;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;
static Job *g_first;
static int g_quit;
static int g_worked_with; /* the MON thread worked with a CPU between two calls: must stay 0 */

static void *host_mon_thread(void *unused)
{
    (void)unused;
    pthread_mutex_lock(&g_lock);
    for (;;)
    {
        while (!g_first && !g_quit)
        {
            pthread_cond_wait(&g_cond, &g_lock);
        }
        if (!g_first)
        {
            break;
        }
        Job *const j = g_first;
        g_first = j->next;
        pthread_mutex_unlock(&g_lock);
        j->res = j->fn(j->arg);
        pthread_mutex_lock(&g_lock);
        g_worked_with += cpu_bound() != NULL;
        j->done = 1;
        pthread_cond_broadcast(&g_cond);
    }
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

static int on_mon_thread(int (*fn)(void *arg), void *arg)
{
    Job j = {fn, arg, 0, 0, NULL};
    pthread_mutex_lock(&g_lock);
    Job **at = &g_first;
    while (*at)
    {
        at = &(*at)->next;
    }
    *at = &j;
    pthread_cond_broadcast(&g_cond);
    while (!j.done)
    {
        pthread_cond_wait(&g_cond, &g_lock);
    }
    pthread_mutex_unlock(&g_lock);
    return j.res;
}

static int mon_enter(void *host, int (*fn)(void *arg), void *arg)
{
    (void)host;
    return on_mon_thread(fn, arg);
}

/* ---- A program of the host ---- */

typedef struct Program
{
    const char *path;
    int unmap_page; /* the page table entry of page 64B taken away after the load */
    volatile int stop;
    MonSession *session;
    Nd100Cpu *cpu;
    Nd100MonGlue glue;
    uint16_t mon;
    Nd100RunResult res;
    char why[512];
    uint16_t work, outer; /* words 1031B and 1032B at the end */
    Nd100Cpu *bound_after;
#ifdef TEST_DEBUGGER
    int number; /* the debugger knows it by this one; 0: not */
    int calls;  /* the monitor calls made so far (atomic) */
    int known;  /* it is in the debugger's table (atomic) */
#endif
} Program;

static int call_glue(void *arg)
{
    Program *const p = arg;
    nd100_mon_glue_call(&p->glue, p->mon);
    return 0;
}

static void handler(void *context, uint16_t mon_number)
{
    Program *const p = context;
    p->mon = mon_number;
#ifdef TEST_DEBUGGER
    (void)__atomic_add_fetch(&p->calls, 1, __ATOMIC_RELAXED);
#endif
    (void)on_mon_thread(call_glue, p);
}

static int call_load(void *arg)
{
    Program *const p = arg;
    Nd100Loaded loaded;
    MonSession *const before = mon_session_serve(p->session);
    Nd100Cpu *const cpu_before = cpu_bind(p->cpu);
    const Nd100LoadResult r = nd100_run_load(p->path, false, &loaded, p->why, sizeof p->why);
    if (r == ND100_LOAD_ARMED && p->unmap_page)
    {
        mms_update_page_table_entry(1, 064, Four, 0);
    }
    (void)cpu_bind(cpu_before);
    (void)mon_session_serve(before);
    return r == ND100_LOAD_ARMED ? 0 : -1;
}

static int call_session_end(void *arg)
{
    Program *const p = arg;
    mon_session_end(p->session);
    mon_session_remove(p->session);
    return 0;
}

static int call_session_start(void *arg)
{
    Program *const p = arg;
    mon_session_init(p->session);
    return mon_session_add(p->session, 0) != 0 ? 0 : -1;
}

static void *program_thread(void *arg)
{
    Program *const p = arg;
    p->res.end = ND100_RUN_LOAD_FAILED;
    p->session = calloc(1, sizeof *p->session);
    p->cpu = cpu_new(p->why, sizeof p->why);
    if (!p->session || !p->cpu || on_mon_thread(call_session_start, p) != 0)
    {
        return NULL;
    }
    if (on_mon_thread(call_load, p) == 0)
    {
        Nd100RunRequest req;
        memset(&req, 0, sizeof req);
        memset(&p->glue, 0, sizeof p->glue);
        p->glue.session = p->session;
        p->glue.collect_stop = 1;
        req.session = p->session;
        req.stop_flag = &p->stop;
        req.mon_handler = handler;
        req.mon_context = p;
        req.mon_glue = &p->glue;
        req.mon_enter = mon_enter;
        req.cpu = p->cpu;
#ifdef TEST_DEBUGGER
        if (p->number)
        {
            check(debugger_add_program(p->cpu, p->number, p->number == 1 ? "A" : "B") == 0 &&
                      debugger_add_program(p->cpu, 9, "B") == -1,
                  "a program is known once");
            __atomic_store_n(&p->known, 1, __ATOMIC_RELEASE);
        }
#endif
        (void)nd100_run_execute(&req, &p->res);
#ifdef TEST_DEBUGGER
        debugger_remove_program(p->cpu, 0);
        __atomic_store_n(&p->known, 0, __ATOMIC_RELEASE);
#endif
        p->bound_after = cpu_bound();
        Nd100Cpu *const before = cpu_bind(p->cpu);
        p->work = (uint16_t)Dbg_ReadPhysicalMemory(01031);
        p->outer = (uint16_t)Dbg_ReadPhysicalMemory(01032);
        (void)cpu_bind(before);
    }
    (void)on_mon_thread(call_session_end, p);
    cpu_free(p->cpu);
    free(p->session);
    p->session = NULL;
    p->cpu = NULL;
    return NULL;
}

static void run_two(Program *a, Program *b)
{
    pthread_t ta, tb;
    pthread_create(&ta, NULL, program_thread, a);
    pthread_create(&tb, NULL, program_thread, b);
    pthread_join(ta, NULL);
    pthread_join(tb, NULL);
}

/* ---- The programs (:BPUN at 001000B) ---- */

/* The loop of tests/speed_run.c with its round count and step: WORK (1031B) at the end is
 * OUTER * sum(STEP .. 65536 * STEP), 16 bits: what the rounds of this CPU alone make. */
static void loop_words(uint16_t *w, uint16_t outer, uint16_t step, uint16_t work)
{
    static const uint16_t loop[] = {
        0044026, 0004026, 0044025, 0060025, 0004023, 0146107, 0044023, 0060020, 0004021,
        0044016, 0130002, 0124001, 0131766, 0044015, 0064015, 0004013, 0131760,
        0153011, /* MON 11B (time used, the register set alone), as a call in between */
        0153000, 0153000, 0153000, 0153000, 0, 0, 1, 0, 0,
    };
    memcpy(w, loop, sizeof loop);
    w[030] = step;
    w[031] = work;
    w[032] = outer;
    w[033] = 1; /* what is subtracted from OUTER */
}

static void put_be16(FILE *f, uint16_t v)
{
    fputc(v >> 8u, f);
    fputc(v & 0xFF, f);
}

static void make_bpun(const char *path, const uint16_t *words, uint16_t n)
{
    static const char pre[] = "\r\n001000/146101\r\n134021\r\n000001";
    uint16_t sum = 0;
    FILE *const f = fopen(path, "wb");
    if (!f)
    {
        perror(path);
        exit(1);
    }
    fwrite(pre, 1, sizeof pre - 1, f);
    fputc('!', f);
    put_be16(f, 01000);
    put_be16(f, n);
    for (uint16_t i = 0; i < n; i++)
    {
        put_be16(f, words[i]);
        sum = (uint16_t)(sum + words[i]);
    }
    put_be16(f, sum);
    put_be16(f, 0); /* action 0: start at once */
    fclose(f);
}

static char g_root[] = "/tmp/nd100x-many-XXXXXX";

static const char *made(char *path, size_t n, const char *name, const uint16_t *words, uint16_t count)
{
    snprintf(path, n, "%s/%s.BPUN", g_root, name);
    make_bpun(path, words, count);
    return path;
}

#ifdef TEST_DEBUGGER
/* ---- A debugger on one of two programs ---- */

static DAPServer *g_srv;

/* What libdap does for a request: the CPU is held, the callback, the CPU is let go. A pause has no
 * request around it. */
static int dap_request(DAPCommandType command)
{
    if (command != DAP_CMD_PAUSE && g_srv->command_callbacks[DAP_WAIT_FOR_DEBUGGER](g_srv) != 0)
    {
        return -1;
    }
    g_srv->current_command.type = command;
    const int r = g_srv->command_callbacks[command](g_srv);
    if (command != DAP_CMD_PAUSE)
    {
        (void)g_srv->command_callbacks[DAP_RELEASE_DEBUGGER](g_srv);
    }
    return r;
}

static int dap_attach(int64_t number)
{
    g_srv->debugger_state.program_context = number;
    return dap_request(DAP_CMD_ATTACH);
}

static int dap_breakpoint(uint32_t address)
{
    InstructionBreakpointCommandContext *const c = &g_srv->current_command.context.instruction_breakpoint;
    uint32_t addresses[1] = {address};
    DAPBreakpoint bp[1];
    memset(c, 0, sizeof *c);
    memset(bp, 0, sizeof bp);
    c->breakpoint_count = 1;
    c->addresses = addresses;
    c->breakpoints = bp;
    const int r = dap_request(DAP_CMD_SET_INSTRUCTION_BREAKPOINTS);
    const int verified = bp[0].verified;
    free((void *)bp[0].message);
    return r == 0 && verified;
}

static int mode_of(const Program *p)
{
    Nd100Cpu *const before = cpu_bind(p->cpu);
    const int mode = (int)cpu_get_run_mode();
    (void)cpu_bind(before);
    return mode;
}

static int calls_of(Program *p)
{
    return __atomic_load_n(&p->calls, __ATOMIC_RELAXED);
}

/* It goes on within 20 seconds. */
static int goes_on(Program *p)
{
    const int before = calls_of(p);
    for (int i = 0; i < 2000; i++)
    {
        if (calls_of(p) > before)
        {
            return 1;
        }
        usleep(10000);
    }
    return 0;
}

static int stands_still(Program *p)
{
    for (int i = 0; i < 2000 && mode_of(p) == CPU_RUNNING; i++)
    {
        usleep(10000);
    }
    usleep(50000); /* the call it may be in */
    const int before = calls_of(p);
    usleep(100000);
    return mode_of(p) != CPU_RUNNING && calls_of(p) == before;
}

static int wait_known(Program *p, int known)
{
    for (int i = 0; i < 2000 && __atomic_load_n(&p->known, __ATOMIC_ACQUIRE) != known; i++)
    {
        usleep(10000);
    }
    return __atomic_load_n(&p->known, __ATOMIC_ACQUIRE) == known;
}

static uint32_t pc_of_attached(void)
{
    StackTraceCommandContext *const s = &g_srv->current_command.context.stack_trace;
    memset(s, 0, sizeof *s);
    const int r = dap_request(DAP_CMD_STACK_TRACE);
    const uint32_t pc = r == 0 && s->frame_count > 0 ? s->frames[0].instruction_pointer_reference : 0xFFFFFFFFu;
    for (int k = 0; k < s->frame_count; k++)
    {
        free((void *)s->frames[k].name);
        free((void *)s->frames[k].source_path);
        free((void *)s->frames[k].source_name);
    }
    free(s->frames);
    return pc;
}

static void two_programs(const char *path)
{
    static Program a, b;
    pthread_t ta, tb;
    a.path = path;
    b.path = path;
    a.number = 1;
    b.number = 2;
    check(dap_attach(-1) != 0, "with no program an attach is refused");
    pthread_create(&ta, NULL, program_thread, &a);
    pthread_create(&tb, NULL, program_thread, &b);
    check(wait_known(&a, 1) && wait_known(&b, 1) && goes_on(&a) && goes_on(&b), "two programs run");
    check(dap_attach(-1) != 0, "an attach that names none of two is refused");
    check(dap_attach(7) != 0, "an attach to a number that is not there is refused");

    check(dap_attach(2) == 0 && dap_request(DAP_CMD_PAUSE) == 0, "attach to B and pause");
    check(stands_still(&b), "B is stopped");
    const uint32_t pc = pc_of_attached();
    check(pc >= 01000 && pc <= 01001 && stands_still(&b), "its stack is read and it stays stopped");
    check(goes_on(&a), "A goes on");
    check(dap_request(DAP_CMD_CONTINUE) == 0 && goes_on(&b), "B goes on");

    check(dap_breakpoint(01001), "a breakpoint in the loop both programs run");
    check(stands_still(&b) && pc_of_attached() == 01001, "it stops B, there");
    check(goes_on(&a) && mode_of(&a) == CPU_RUNNING, "A goes on");
    check(dap_request(DAP_CMD_NEXT) == 0 && stands_still(&b) && pc_of_attached() == 01000, "a step of B");
    check(goes_on(&a), "A goes on");

    check(dap_attach(1) == 0 && stands_still(&b), "attach to A: B stays stopped");
    check(goes_on(&a), "A goes on: the breakpoint was B's");
    check(dap_breakpoint(01001) && stands_still(&a), "a breakpoint stops A");
    check(dap_attach(2) == 0 && dap_request(DAP_CMD_CONTINUE) == 0 && goes_on(&b), "back to B: it goes on");
    check(stands_still(&a), "A stays stopped");

    __atomic_store_n(&b.stop, 1, __ATOMIC_RELEASE);
    pthread_join(tb, NULL);
    check(b.res.end == ND100_RUN_ABORTED, "B is ended");
    check(dap_request(DAP_CMD_CONTINUE) != 0, "a program that has ended takes no requests");
    check(g_srv->command_callbacks[DAP_CHECK_CPU_EVENTS](g_srv) == 0, "its end is told");
    check(dap_attach(-1) == 0 && dap_request(DAP_CMD_CONTINUE) == 0 && goes_on(&a),
          "the one that is left is taken without a number");
    __atomic_store_n(&a.stop, 1, __ATOMIC_RELEASE);
    pthread_join(ta, NULL);
    check(a.res.end == ND100_RUN_ABORTED && cpu_count() == 0, "A is ended");
}

/* A program that waits in a monitor call (104B, 4 seconds) is there for the debugger at once. */
static void waiting_program(const char *path)
{
    static Program p;
    pthread_t t;
    struct timespec t0, t1;
    memset(&p, 0, sizeof p);
    p.path = path;
    p.number = 1;
    pthread_create(&t, NULL, program_thread, &p);
    check(wait_known(&p, 1), "a program that waits");
    for (int i = 0; i < 2000 && calls_of(&p) == 0; i++)
    {
        usleep(10000);
    }
    usleep(200000);
    (void)clock_gettime(CLOCK_MONOTONIC, &t0);
    check(dap_attach(1) == 0 && dap_request(DAP_CMD_PAUSE) == 0, "attach and pause");
    const uint32_t pc = pc_of_attached();
    (void)clock_gettime(CLOCK_MONOTONIC, &t1);
    const double s = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
    check(s < 2.0 && pc >= 01001 && pc <= 01002, "in less than 2 seconds, inside the wait");
    printf("  %.2f s, P=%06o\n", s, (unsigned)pc);
    sleep(5);
    check(__atomic_load_n(&p.known, __ATOMIC_ACQUIRE) == 1, "after the wait it is stopped, not ended");
    check(dap_request(DAP_CMD_CONTINUE) == 0, "continue");
    pthread_join(t, NULL);
    check(p.res.end == ND100_RUN_ENDED, "and it ends by itself");
    (void)g_srv->command_callbacks[DAP_CHECK_CPU_EVENTS](g_srv);
}

static void debugger_tests(void)
{
    static const uint16_t loop[] = {0153011, 0124377}; /* MON 11B, JMP *-1 */
    static const uint16_t hold[] = {0044003, 0153104, 0153000, 01004, 01006, 01007, 4, 2};
    char path_loop[200];
    char path_hold[200];
    DAPServerConfig config;
    memset(&config, 0, sizeof config);
    config.transport.type = DAP_TRANSPORT_TCP;
    config.transport.config.tcp.host = "localhost";
    g_srv = dap_server_create(&config);
    check(g_srv && debugger_bind_server(g_srv) == 0, "a debugger");
    debugger_install();
    two_programs(made(path_loop, sizeof path_loop, "LOOP", loop, 2));
    waiting_program(made(path_hold, sizeof path_hold, "HOLD", hold, 8));
    dap_server_free(g_srv);
}
#endif

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    const int starts = argc > 1 ? atoi(argv[1]) : 100;
    char why[256], path_a[200], path_b[200], path_bad[200], path_end[200], path_hang[200], path_priv[200];
    if (!mkdtemp(g_root) || chdir(g_root) != 0)
    {
        perror(g_root);
        return 1;
    }
    mon_init();
    mon_file_table_init();
    mon_config_set_sintran_root(g_root);

    char none[100] = "";
    check(nd100_run_load("/dev/null", false, &(Nd100Loaded){0}, none, sizeof none) == ND100_LOAD_FAILED &&
              strstr(none, "works with no ND-100 CPU") != NULL,
          "a load on a thread that works with no CPU is refused by name");
    Nd100MachineSettings s;
    nd100_run_machine_defaults(&s);
    check(nd100_run_machine_start(&s, why, sizeof why) == 0, "machine start");

    pthread_t mon;
    pthread_create(&mon, NULL, host_mon_thread, NULL);

    /* Two programs at a time, different step and round count */
    uint16_t w[034];
    loop_words(w, 5, 1, 0);
    static Program a, b;
    a.path = made(path_a, sizeof path_a, "A", w, 034);
    loop_words(w, 3, 3, 0123);
    b.path = made(path_b, sizeof path_b, "B", w, 034);
    run_two(&a, &b);
    /* A: 5 rounds of 1 + 2 + .. + 65535 + 0 = 100000B * 177777B, 16 bits 100000B, odd rounds
     * B: 3 rounds of the multiples of 3, all 65536 words once each: the same sum */
    check(a.res.end == ND100_RUN_ENDED && b.res.end == ND100_RUN_ENDED, "two programs at a time both end with MON 0B");
    if (a.res.end != ND100_RUN_ENDED || b.res.end != ND100_RUN_ENDED)
    {
        printf("  %d %s%s\n  %d %s%s\n", (int)a.res.end, a.why, a.res.text, (int)b.res.end, b.why, b.res.text);
    }
    check(a.work == 0100000 && a.outer == 0 && b.work == 0100123 && b.outer == 0,
          "and each has the sums of its own rounds in its own memory");
    printf("  A %06o %06o, B %06o %06o\n", (unsigned)a.work, (unsigned)a.outer, (unsigned)b.work, (unsigned)b.outer);
    check(a.bound_after == NULL && b.bound_after == NULL, "the thread works with no CPU after the run, as before it");

    /* The machine's settings cannot change under a CPU */
    {
        Nd100Cpu *const cpu = cpu_new(why, sizeof why);
        check(cpu != NULL && nd100_run_machine_start(&s, why, sizeof why) == -1 && strstr(why, "CPUs already"),
              "a machine start while there is a CPU is refused by name");
        cpu_free(cpu);
        check(cpu_count() == 0 && nd100_run_machine_start(&s, why, sizeof why) == 0, "and made again after the last one");
    }

    /* A fault in a monitor call on the MON thread, while another program runs */
    {
        static const uint16_t bad[] = {0054003, 0153003, 0153000, 0150000}; /* tests/test_run_end.c */
        static Program f, g;
        f.path = made(path_bad, sizeof path_bad, "BAD", bad, 4);
        f.unmap_page = 1;
        g.path = path_b;
        run_two(&f, &g);
        check(f.res.end == ND100_RUN_FAULT && strstr(f.res.text, "read address 150000B"),
              "a monitor call that reads a page the program does not have: ended by name");
        check(g.res.end == ND100_RUN_ENDED && g.work == 0100123, "and the other program goes on");
    }
    /* A privileged instruction (IOX 305: no device is there either) ends its own program only */
    {
        static const uint16_t iox[] = {0164305, 0153000};
        static Program f, g;
        f.path = made(path_priv, sizeof path_priv, "PRIV", iox, 2);
        g.path = path_a;
        run_two(&f, &g);
        check(f.res.end == ND100_RUN_FAULT && strstr(f.res.text, "privileged instruction 164305B"),
              "IOX: ended by name");
        check(g.res.end == ND100_RUN_ENDED && g.work == 0100000, "and the other program goes on");
    }
    /* A program that hangs, ended by its stop flag while the other runs */
    {
        static const uint16_t hang[] = {0124000}; /* JMP * */
        static Program f, g;
        pthread_t tf, tg;
        f.path = made(path_hang, sizeof path_hang, "HANG", hang, 1);
        g.path = path_a;
        pthread_create(&tf, NULL, program_thread, &f);
        pthread_create(&tg, NULL, program_thread, &g);
        pthread_join(tg, NULL);
        __atomic_store_n(&f.stop, 1, __ATOMIC_RELEASE);
        pthread_join(tf, NULL);
        check(f.res.end == ND100_RUN_ABORTED && g.res.end == ND100_RUN_ENDED && g.work == 0100000,
              "a hanging program is ended by its stop flag, the other has ended by itself");
    }
#ifdef TEST_DEBUGGER
    debugger_tests();
#endif
    /* Starts and stops: two threads at a time */
    {
        static const uint16_t leave[] = {0153000};
        made(path_end, sizeof path_end, "END", leave, 1);
        int ended = 0;
        for (int i = 0; i < starts; i += 2)
        {
            static Program f, g;
            memset(&f, 0, sizeof f);
            memset(&g, 0, sizeof g);
            f.path = path_end;
            g.path = path_end;
            run_two(&f, &g);
            ended += (f.res.end == ND100_RUN_ENDED) + (g.res.end == ND100_RUN_ENDED);
        }
        printf("  %d of %d ended\n", ended, starts);
        check(ended == starts && cpu_count() == 0, "starts and stops, two at a time");
    }

    pthread_mutex_lock(&g_lock);
    g_quit = 1;
    pthread_cond_broadcast(&g_cond);
    pthread_mutex_unlock(&g_lock);
    pthread_join(mon, NULL);
    check(g_worked_with == 0, "the MON thread works with no CPU between the calls");
    nd100_run_machine_stop();

    char cmd[300];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", g_root);
    if (chdir("/") != 0 || system(cmd) != 0)
    {
        fprintf(stderr, "could not remove %s\n", g_root);
    }
    printf("run_many: %d checks, %d failed\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
