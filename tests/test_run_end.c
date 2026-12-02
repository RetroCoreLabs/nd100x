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
 */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "nd100_run.h"
#include "cpu_protos.h"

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

static void make_bpun(const char *path, uint16_t word)
{
    static const char pre[] = "\r\n164316/125001\r\n001000\r\n164316";
    FILE *f = fopen(path, "wb");
    fwrite(pre, 1, sizeof pre - 1, f);
    fputc('!', f);
    put_be16(f, 01000);
    put_be16(f, 1);
    put_be16(f, word);
    put_be16(f, word); /* checksum: the sum of the words */
    put_be16(f, 0);    /* action 0: start at once */
    fclose(f);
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

static Nd100RunEnd run(const char *path, Mode mode, Nd100RunResult *res)
{
    Nd100MonGlue glue;
    memset(&glue, 0, sizeof glue);
    glue.collect_stop = 1;
    g_thread.glue = &glue;

    Nd100RunRequest req;
    memset(&req, 0, sizeof req);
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

int main(void)
{
    char root[] = "/tmp/nd100x-runend-XXXXXX";
    if (!mkdtemp(root))
    {
        perror("mkdtemp");
        return 1;
    }
    char leave[600], unknown[600], priv[600], illegal[600];
    snprintf(leave, sizeof leave, "%s/LEAVE.BPUN", root);
    snprintf(unknown, sizeof unknown, "%s/UNKNOWN.BPUN", root);
    make_bpun(leave, 0153000);
    make_bpun(unknown, 0153145);
    snprintf(priv, sizeof priv, "%s/PRIV.BPUN", root);
    make_bpun(priv, 0150401); /* IOF */
    snprintf(illegal, sizeof illegal, "%s/ILLEGAL.BPUN", root);

    Nd100MachineSettings s;
    char why[256];
    nd100_run_machine_defaults(&s);
    if (nd100_run_machine_start(&s, why, sizeof why) != 0)
    {
        printf("machine start failed: %s\n", why);
        return 1;
    }
    /* mon_init (in nd100x_ndmon_enable) opens the scratch file before the root is set, under
     * the working folder: work in the temporary folder so nothing is left behind. */
    char cwd[600];
    if (!getcwd(cwd, sizeof cwd) || chdir(root) != 0)
    {
        perror("chdir");
        return 1;
    }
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
        /* SINTRAN ends a program at a privileged instruction; with no SINTRAN the CPU went on */
        Nd100RunResult res;
        check(run(priv, NO_HANDLER, &res) == ND100_RUN_MON_STOP &&
                  strstr(res.text, "privileged instruction 150401B at P=001000B") != NULL,
              "IOF: ND100_RUN_MON_STOP with a text naming the instruction and its address");
        printf("  %s", res.text);
    }
    {
        /* The same for an illegal instruction, with SINTRAN's own line (lane 2, 2026-12-02) */
        static const uint16_t words[] = {0140177, 0141100, 0142501};
        for (int i = 0; i < 3; i++)
        {
            Nd100RunResult res;
            char what[200];
            make_bpun(illegal, words[i]);
            snprintf(what, sizeof what, "%06oB: ND100_RUN_MON_STOP with SINTRAN's line", words[i]);
            check(run(illegal, NO_HANDLER, &res) == ND100_RUN_MON_STOP &&
                      strcmp(res.text, "\n  ERROR 24 AT   1001; ILLEGAL INSTRUCTION\n") == 0, what);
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
    char cmd[700];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", root);
    if (system(cmd) != 0)
    {
        fprintf(stderr, "could not remove %s\n", root);
    }
    printf("run_end: %d checks, %d failed\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
