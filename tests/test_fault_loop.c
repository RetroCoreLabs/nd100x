/*
 * test_fault_loop.c - cpu_run gives its caller the CPU back when every instruction faults
 * (nd-lang BUGS.md P21): the slice ends, a stop request is seen, the instruction limit ends the
 * run. Before, the fault's longjmp went past the tick count and cpu_run did not return.
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * Case 1: memory full of an illegal instruction (140177B). Case 2: paging on and a fetch from a
 * page that may not be fetched from. The interrupt system is off (on in the STOP case). Each case
 * is a child process with a 10 second alarm, because a cpu_run that does not return is the fault.
 */
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "nd100_run.h"
#include "cpu_protos.h"

static int g_fails = 0;

static void check(int ok, const char *what)
{
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    fflush(stdout);
    if (!ok)
    {
        g_fails++;
    }
}

enum
{
    SLICE, /* cpu_run(5000) comes back with no ticks left */
    LIMIT, /* cpu_run(-1) ends at the instruction limit */
    STOP,  /* nd100_run_execute ends ABORTED at the stop flag */
    NAMED  /* nd100_run_execute ends by itself, the fault named */
};

static int child(int fetch_fault, int what)
{
    Nd100MachineSettings ms;
    char why[256];
    nd100_run_machine_defaults(&ms);
    if (nd100_run_machine_start(&ms, why, sizeof why) != 0)
    {
        return 9;
    }
    for (uint32_t a = 0; a < 0200000u; a++)
    {
        cpu_memory_write(0140177, (uint16_t)a, false, WRITEMODE_WORD);
    }
    gPC = 0;
    if (fetch_fault)
    {
        cpu_setbit_sts_msb(STS_PAGING_ON, 1); /* the words above are in page table 0: write and read, no fetch */
    }
    cpu_set_run_mode(CPU_RUNNING);
    alarm(10);
    if (what == SLICE)
    {
        const int left = cpu_run(5000);
        /* Outside nd100_run_execute (a booted SINTRAN) an illegal instruction stops nothing: the
         * CPU runs and IID bit 4 tells the operating system. */
        if (!fetch_fault && (cpu_get_run_mode() != CPU_RUNNING || !(gIID & (1 << 4))))
        {
            return 2;
        }
        return left == 0 ? 0 : 1;
    }
    if (what == LIMIT)
    {
        g_cpu_max_instr = 2000;
        (void)cpu_run(-1);
        return cpu_get_run_mode() == CPU_SHUTDOWN ? 0 : 1;
    }
    volatile int stop = 1;
    Nd100RunRequest req;
    memset(&req, 0, sizeof req);
    static Nd100RunResult res;
    if (what == NAMED)
    {
        return nd100_run_execute(&req, &res) == ND100_RUN_FAULT &&
                       strstr(res.text, "protect violation at P=000000B, address 000000B") != NULL
                   ? 0
                   : 1;
    }
    /* A program that takes the interrupt itself goes on until the stop: level 14 faults too. */
    cpu_setbit_sts_msb(STS_INTERRUPT_ON, 1);
    gIIE |= (1u << 2u) | (1u << 3u);
    gPIE |= 1u << 14u;
    req.stop_flag = &stop;
    return nd100_run_execute(&req, &res) == ND100_RUN_ABORTED ? 0 : 1;
}

static void run_case(int fetch_fault, int what, const char *name)
{
    fflush(stdout);
    const pid_t pid = fork();
    if (pid == 0)
    {
        _exit(child(fetch_fault, what));
    }
    int st = 0;
    (void)waitpid(pid, &st, 0);
    check(WIFEXITED(st) && WEXITSTATUS(st) == 0, name);
}

int main(void)
{
    run_case(0, SLICE, "illegal words: cpu_run returns after its slice");
    run_case(1, SLICE, "fetch fault: cpu_run returns after its slice");
    run_case(0, LIMIT, "illegal words: the instruction limit ends the run");
    run_case(1, LIMIT, "fetch fault: the instruction limit ends the run");
    run_case(1, STOP, "fetch fault, the program's own level 14: the stop flag ends the run, ABORTED");
    run_case(1, NAMED, "fetch fault: the run ends by itself, the fault named");
    printf("fault_loop: %d failed\n", g_fails);
    return g_fails ? 1 : 0;
}
