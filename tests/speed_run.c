/*
 * speed_run.c - one ND-100 program through nd100_run; prints its instructions and the user time of
 * the run. Used by tools/speed-compare.sh, not a ctest.
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * Usage: speed_run loop [CODEFILE RANGES]   (with the code and write recorder on, cpu_recorder.h)
 *        speed_run <sintran root> <user> <path of the :PROG> <what is typed, \r for RETURN>
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>

#include "nd100_run.h"
#include "cpu_protos.h"
#include "cpu_recorder.h"
#include <ndmon/mon.h>
#include <ndmon/mon_config.h>
#include <ndmon/mon_file_table.h>

static const char *s_typed = "";

static int con_read(void *c)
{
    (void)c;
    return *s_typed ? (unsigned char)*s_typed++ : -1;
}
static bool con_available(void *c)
{
    (void)c;
    return *s_typed != 0;
}
static int con_wait(void *c)
{
    (void)c;
    return *s_typed != 0;
}
static void con_write(void *c, int ch)
{
    (void)c;
    if (getenv("SPEED_SHOW"))
    {
        fputc(ch & 0x7F, stderr);
    }
}
static ConsoleIO s_console = {.read_char = con_read,
                              .write_char = con_write,
                              .char_available = con_available,
                              .wait_for_input = con_wait,
                              .wait_for_new_input = con_wait};

/* At 001000B: 8 times 65536 rounds of loads, adds and stores in memory, a register copy and jumps;
 * then MON 0B. */
static const uint16_t s_loop[] = {
    /* 1000 */ 0044000 + 026, /* LDA  ZERO  (1026) */
    /* 1001 */ 0004000 + 026, /* STA  INNER (1027) */
    /* 1002 */ 0044000 + 025, /* LDA  INNER (1027) */
    /* 1003 */ 0060000 + 025, /* ADD  ONE   (1030) */
    /* 1004 */ 0004000 + 023, /* STA  INNER (1027) */
    /* 1005 */ 0146107,       /* COPY SA DX */
    /* 1006 */ 0044000 + 023, /* LDA  WORK  (1031) */
    /* 1007 */ 0060000 + 020, /* ADD  INNER (1027) */
    /* 1010 */ 0004000 + 021, /* STA  WORK  (1031) */
    /* 1011 */ 0044000 + 016, /* LDA  INNER (1027) */
    /* 1012 */ 0130000 + 2,   /* JAP  *+2   (1014) */
    /* 1013 */ 0124000 + 1,   /* JMP  *+1   (1014) */
    /* 1014 */ 0131400 + 0366,/* JAF  *-12B (1002) */
    /* 1015 */ 0044000 + 015, /* LDA  OUTER (1032) */
    /* 1016 */ 0064000 + 012, /* SUB  ONE   (1030) */
    /* 1017 */ 0004000 + 013, /* STA  OUTER (1032) */
    /* 1020 */ 0131400 + 0360,/* JAF  *-20B (1000) */
    /* 1021 */ 0153000,       /* MON  0B */
    /* 1022 */ 0153000,
    /* 1023 */ 0153000,
    /* 1024 */ 0153000,
    /* 1025 */ 0153000,
    /* 1026 ZERO  */ 0,
    /* 1027 INNER */ 0,
    /* 1030 ONE   */ 1,
    /* 1031 WORK  */ 0,
    /* 1032 OUTER */ 8,
};

static void put_be16(FILE *f, uint16_t v)
{
    fputc((v >> 8u) & 0xFF, f);
    fputc(v & 0xFF, f);
}

/* A :BPUN at 001000B that starts there (the form of test_run_console.c). */
static int make_bpun(const char *path)
{
    static const char pre[] = "\r\n001000/146101\r\n134021\r\n000001";
    const uint16_t n = (uint16_t)(sizeof s_loop / sizeof s_loop[0]);
    uint16_t sum = 0;
    FILE *const f = fopen(path, "wb");
    if (!f)
    {
        perror(path);
        return -1;
    }
    fwrite(pre, 1, sizeof pre - 1, f);
    fputc(33, f); /* the exclamation mark */
    put_be16(f, 01000);
    put_be16(f, n);
    for (uint16_t i = 0; i < n; i++)
    {
        put_be16(f, s_loop[i]);
        sum = (uint16_t)(sum + s_loop[i]);
    }
    put_be16(f, sum);
    put_be16(f, 0); /* action 0: start at once */
    return fclose(f);
}

static void unescape(char *s)
{
    char *o = s;
    for (; *s; s++)
    {
        if (s[0] == 92 && s[1] == 114) /* backslash r */
        {
            *o++ = 13;
            s++;
        }
        else
        {
            *o++ = *s;
        }
    }
    *o = 0;
}

static double user_seconds(void)
{
    struct rusage u;
    (void)getrusage(RUSAGE_SELF, &u);
    return (double)u.ru_utime.tv_sec + (double)u.ru_utime.tv_usec / 1e6;
}

int main(int argc, char **argv)
{
    char root[] = "/tmp/nd100x-speed-XXXXXX";
    char path[300];
    char why[512];
    const int loop = (argc == 2 || argc == 4) && strcmp(argv[1], "loop") == 0;
    if (!loop && argc != 5)
    {
        fprintf(stderr, "usage: speed_run loop [CODEFILE RANGES] | "
                        "speed_run <root> <user> <:PROG> <typed>\n");
        return 2;
    }
    if (!mkdtemp(root))
    {
        perror(root);
        return 1;
    }
    (void)snprintf(path, sizeof path, "%s/LOOP.BPUN", root);
    Nd100MachineSettings s;
    nd100_run_machine_defaults(&s);
    if (nd100_run_machine_start(&s, why, sizeof why) != 0)
    {
        fprintf(stderr, "%s\n", why);
        return 1;
    }
    Nd100Cpu *const cpu = cpu_new(why, sizeof why);
    if (!cpu)
    {
        fprintf(stderr, "%s\n", why);
        return 1;
    }
    (void)cpu_bind(cpu);
    if (!loop)
    {
        unescape(argv[4]);
        s_typed = argv[4];
    }
    (void)nd100x_ndmon_enable(NULL, NULL, loop ? root : argv[1], loop ? "SYSTEM" : argv[2]);
    mon_file_table_set_console(&s_console);
    nd100x_ndmon_set_command_text("");
    Nd100RunRequest req;
    Nd100RunResult res;
    Nd100Loaded loaded;
    memset(&req, 0, sizeof req);
    int failed = 1;
    if ((loop && make_bpun(path) != 0) ||
        nd100_run_load(loop ? path : argv[3], false, &loaded, why, sizeof why) != ND100_LOAD_ARMED)
    {
        fprintf(stderr, "not loaded: %s\n", why);
    }
    else
    {
        if (loop && argc == 4 && (recorder_code_start(argv[2], why, sizeof why) != 0 ||
                                  recorder_writes_start(argv[3], NULL, why, sizeof why) != 0))
        {
            fprintf(stderr, "%s\n", why);
            return 1;
        }
        const double before = user_seconds();
        const Nd100RunEnd end = nd100_run_execute(&req, &res);
        const double after = user_seconds();
        (void)recorder_finish();
        printf("%llu %.6f\n", (unsigned long long)g_instr_counter, after - before);
        failed = end != ND100_RUN_ENDED;
        if (failed)
        {
            fprintf(stderr, "end %d: %s\n", (int)end, res.text);
        }
    }
    (void)cpu_bind(NULL);
    cpu_free(cpu);
    nd100_run_machine_stop();
    char cmd[300];
    (void)snprintf(cmd, sizeof cmd, "rm -rf '%s'", root); /* ndmonlib's files too */
    if (system(cmd) != 0)
    {
        fprintf(stderr, "could not remove %s\n", root);
    }
    return failed;
}
