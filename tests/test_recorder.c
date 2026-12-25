/*
 * test_recorder.c - the code and write recorder (src/cpu/cpu_recorder.h): a fetched word is
 * counted once with its hits, a write into a range is logged and one outside is not, and a
 * recorder that is off makes no file.
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * Each case runs in a child process, because the recorder and the machine are one per process.
 * Paging and the interrupt system are off, so the CPU is on level 0 and physical = virtual.
 */
#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "nd100_run.h"
#include "cpu_protos.h"
#include "cpu_recorder.h"

static int s_fails = 0;
static char s_dir[] = "/tmp/nd100x-rec-test-XXXXXX";

static void check(int ok, const char *what)
{
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    fflush(stdout);
    if (!ok)
    {
        s_fails++;
    }
}

static int start_machine(void)
{
    Nd100MachineSettings ms;
    char why[256];
    nd100_run_machine_defaults(&ms);
    if (nd100_run_machine_start(&ms, why, sizeof why) != 0)
    {
        fprintf(stderr, "%s\n", why);
        return -1;
    }
    gPC = 0;
    cpu_set_run_mode(CPU_RUNNING);
    return 0;
}

/* Read a whole small file into buf; -1 when it is not there. */
static int read_file(const char *path, char *buf, size_t len)
{
    FILE *const f = fopen(path, "r");
    if (!f)
    {
        return -1;
    }
    const size_t n = fread(buf, 1, len - 1u, f);
    buf[n] = '\0';
    (void)fclose(f);
    return 0;
}

/* The lines of text that are not comments, one after the other in out. */
static int data_lines(const char *text, char *out, size_t len)
{
    int n = 0;
    size_t o = 0;
    for (const char *p = text; *p;)
    {
        const char *e = strchr(p, '\n');
        const size_t l = e ? (size_t)(e - p) + 1u : strlen(p);
        if (*p != '#' && o + l < len)
        {
            memcpy(out + o, p, l);
            o += l;
            n++;
        }
        p += l;
    }
    out[o] = '\0';
    return n;
}

/* Case 1: JMP * at 000000B runs N times: one entry, N hits, and the file says so. */
static int child_code(void)
{
    char path[300];
    char why[256];
    char text[4096];
    char lines[4096];
    char want[128];
    (void)snprintf(path, sizeof path, "%s/code.txt", s_dir);
    if (start_machine() != 0 || recorder_code_start(path, why, sizeof why) != 0)
    {
        return 9;
    }
    cpu_memory_write(0124000, 0, false, WRITEMODE_WORD); /* 000000B JMP *+0 */
    const uint64_t before = g_instr_counter;
    (void)cpu_run(100);
    const uint64_t ran = g_instr_counter - before;
    if (ran == 0 || recorder_code_entries() != 1 || recorder_code_hits(0, 0, -1, 0) != ran)
    {
        return 1;
    }
    if (recorder_finish() != 0 || read_file(path, text, sizeof text) != 0 ||
        data_lines(text, lines, sizeof lines) != 1)
    {
        return 2;
    }
    (void)snprintf(want, sizeof want, "00000000 000000 00 - %llu\n", (unsigned long long)ran);
    return strcmp(lines, want) == 0 ? 0 : 3;
}

/* Case 2: STA into 000020B (in the range) and into 000021B (outside), then JMP *. Exactly one
 * line: 000020B, old 000111B, new 001234B, P 000001B, source CPU. */
static int child_writes(void)
{
    char ranges[300];
    char log[300];
    char why[256];
    char text[4096];
    char lines[4096];
    (void)snprintf(ranges, sizeof ranges, "%s/ranges.txt", s_dir);
    (void)snprintf(log, sizeof log, "%s/ranges.txt.log", s_dir);
    FILE *const f = fopen(ranges, "w");
    if (!f)
    {
        return 9;
    }
    (void)fprintf(f, "# one word\n20B 20B\n");
    (void)fclose(f);
    if (start_machine() != 0)
    {
        return 9;
    }
    cpu_memory_write(0004020, 0, false, WRITEMODE_WORD);   /* 000000B STA *+20B -> 000020B */
    cpu_memory_write(0004020, 1, false, WRITEMODE_WORD);   /* 000001B STA *+20B -> 000021B */
    cpu_memory_write(0124000, 2, false, WRITEMODE_WORD);   /* 000002B JMP *+0 */
    cpu_memory_write(0000111, 020, false, WRITEMODE_WORD); /* the old value */
    gA = 01234;
    /* No ",LOG" part: the log is RANGES.log. */
    if (recorder_writes_start_spec(ranges, why, sizeof why) != 0)
    {
        fprintf(stderr, "%s\n", why);
        return 9;
    }
    (void)cpu_run(10);
    const uint16_t outside = (uint16_t)cpu_memory_read(021, false);
    if (recorder_finish() != 0 || read_file(log, text, sizeof text) != 0)
    {
        return 1;
    }
    const int n = data_lines(text, lines, sizeof lines);
    printf("    log: %s", lines);
    fflush(stdout);
    unsigned phys = 0;
    unsigned old_value = 0;
    unsigned new_value = 0;
    unsigned pc = 0;
    unsigned level = 0;
    unsigned pcr = 0;
    char pt[8];
    char apt[8];
    char src[8];
    if (n != 1 || sscanf(lines, "%o %o %o %o %o %o %7s %7s %7s", &phys, &old_value, &new_value,
                         &pc, &level, &pcr, pt, apt, src) != 9)
    {
        return 2;
    }
    /* P has moved past the STA at 000000B when the write is made. */
    if (phys != 020 || old_value != 0111 || new_value != 01234 || pc != 1 || level != 0 ||
        strcmp(pt, "-") != 0 || strcmp(src, "CPU") != 0 || outside != 01234)
    {
        return 3;
    }
    return 0;
}

/* Case 3: the recorder off: the CPU runs, recorder_finish() makes no file at all. */
static int child_off(void)
{
    if (start_machine() != 0)
    {
        return 9;
    }
    cpu_memory_write(0004020, 0, false, WRITEMODE_WORD);
    cpu_memory_write(0124000, 1, false, WRITEMODE_WORD);
    (void)cpu_run(100);
    if (g_rec_code_on || g_rec_writes_on || recorder_finish() != 0)
    {
        return 1;
    }
    DIR *const d = opendir(s_dir);
    if (!d)
    {
        return 9;
    }
    int files = 0;
    for (struct dirent *e = readdir(d); e != NULL; e = readdir(d))
    {
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0)
        {
            files++;
        }
    }
    (void)closedir(d);
    return files == 0 ? 0 : 2;
}

/* Case 4: a ranges file with a line that is not a range is refused, and makes no log. */
static int child_bad_ranges(void)
{
    char ranges[300];
    char why[256];
    (void)snprintf(ranges, sizeof ranges, "%s/bad.txt", s_dir);
    FILE *const f = fopen(ranges, "w");
    if (!f)
    {
        return 9;
    }
    (void)fprintf(f, "20B 10B\n"); /* END before START */
    (void)fclose(f);
    if (recorder_writes_start(ranges, NULL, why, sizeof why) == 0)
    {
        return 1;
    }
    char log[320];
    (void)snprintf(log, sizeof log, "%s.log", ranges);
    const int there = access(log, F_OK) == 0;
    (void)remove(ranges);
    return there ? 2 : 0;
}

static void clear_dir(void)
{
    DIR *const d = opendir(s_dir);
    if (!d)
    {
        return;
    }
    char path[600];
    for (struct dirent *e = readdir(d); e != NULL; e = readdir(d))
    {
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0)
        {
            (void)snprintf(path, sizeof path, "%s/%s", s_dir, e->d_name);
            (void)remove(path);
        }
    }
    (void)closedir(d);
}

static void run_case(int (*fn)(void), const char *name)
{
    clear_dir();
    fflush(stdout);
    const pid_t pid = fork();
    if (pid == 0)
    {
        alarm(10);
        _exit(fn());
    }
    int st = 0;
    (void)waitpid(pid, &st, 0);
    if (!(WIFEXITED(st) && WEXITSTATUS(st) == 0))
    {
        printf("    (child ended with %d)\n", WIFEXITED(st) ? WEXITSTATUS(st) : -1);
    }
    check(WIFEXITED(st) && WEXITSTATUS(st) == 0, name);
}

int main(void)
{
    if (!mkdtemp(s_dir))
    {
        perror(s_dir);
        return 1;
    }
    run_case(child_code, "a fetched word appears once, with its count");
    run_case(child_writes, "a write in a range is logged, one outside is not");
    run_case(child_off, "the recorder off makes no file");
    run_case(child_bad_ranges, "a bad ranges file is refused");
    clear_dir();
    (void)rmdir(s_dir);
    printf("%d failed\n", s_fails);
    return s_fails == 0 ? 0 : 1;
}
