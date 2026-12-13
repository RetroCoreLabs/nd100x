/*
 * test_bkpt_context.c - breakpoints and single steps belong to one program.
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * Under SINTRAN III many programs run on the same virtual addresses: the monitor
 * and the drivers on their own interrupt levels, and the RT programs on one level
 * with their own page tables (the PCR of that level). The debugger names one
 * program by its level and its PCR. These checks run the real cpu_run() and the
 * breakpoint manager (cpu_bkpt.c) on a two-level program:
 *   - a breakpoint on the first instruction a level runs after a level switch
 *     stops there (before, it was never hit: the switch was made at the start of
 *     the next tick, after the breakpoint check);
 *   - a breakpoint tied to a level and PCR does not stop other code at the same
 *     address, and does stop its own program;
 *   - a user breakpoint with no level of its own follows the program of the
 *     session (bkpt_program_set), also the one taken from the first stop;
 *   - a single step of the program on level 0 does not end on level 1 when the
 *     instruction switches level: it ends on the next instruction of level 0,
 *     after level 1 has run and given the CPU back;
 *   - a step over a call (debugger_step_cpu) ends where the routine comes back: one
 *     word after the link (a skip return, the normal return of a PLANC routine) or
 *     at the link (EXIT), and leaves no temporary breakpoint at the other one;
 *   - a user breakpoint inside the routine ends that step, and a continue after it does
 *     not stop at a temporary breakpoint the step had armed.
 *   - clearing the breakpoints of one source file leaves those of another source file.
 *   - a [address] in a condition reads through the page table without the CPU's own
 *     read: a page with no permission bits leaves PGS and the internal interrupt
 *     detect register (IID) as they were, and the condition is an error, not 0
 *     (BUGS.md D11); a mapped word is read and compared.
 *
 * The program, physical words, paging off, interrupt system on:
 *   level 0:  0: SAA 2      A = 2
 *             1: TRR PID    PID = A: asks for level 1
 *             2: SAA 3      A = 3
 *             3: JMP *+0    stays here
 *   level 1:  100: SAA 5    A = 5
 *             101: WAIT     gives level 1 up, back to level 0
 *             102: JMP *+0
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>

#include "cpu_types.h"
#include "dap_server.h"
#include "debugger.h"
#include "expr_eval.h"

// clang-format off
#define OP_SAA_2   0170402
#define OP_SAA_3   0170403
#define OP_SAA_5   0170405
#define OP_TRR_PID 0150106
#define OP_WAIT    0151000
#define OP_JMP_0   0124000   /* JMP, P-relative displacement 0 */
#define OP_JPL_10  0134010   /* JPL, P-relative displacement 10 */
#define OP_SKIP_RET 0146547  /* COPY AD1 SL DX: X = L + 1 */
#define OP_COPY_SX_DP 0146172 /* P = X */
#define OP_EXIT    0146142   /* COPY SL DP: P = L */
#define L1_START   0100
#define PCR_L0     0000000
#define PCR_L1     0004204   /* a PCR measured for an RT program on level 1 */
#define PCR_OTHER  0021606   /* the PCR of another program measured on level 1 */
// clang-format on

#define TEST_LOCAL_WORDS 0x10000

static int s_failed = 0;
static int s_checks = 0;

#define CHECK(cond, msg)                                                                 \
    do                                                                                   \
    {                                                                                    \
        s_checks++;                                                                      \
        if (!(cond))                                                                     \
        {                                                                                \
            printf("  FAIL: %s (%s:%d)\n", (msg), __FILE__, __LINE__);                   \
            s_failed++;                                                                  \
        }                                                                                \
    } while (0)


/* Zeroed registers, local memory, MMS-1 tables and the dispatch table (as
 * test_cpu_ring.c), the program above, level 0 at word 0, level 1 enabled. */
static void fixture(int32_t pcr_level1)
{
    memset(g_reg, 0, sizeof(*g_reg));
    g_nd_memsize = TEST_LOCAL_WORDS;
    mms_memory_banks_init();
    g_mms_type = MMS1;
    mms_destroy_paging_tables(); /* the tables of the previous fixture */
    if (!mms_create_paging_tables())
    {
        printf("  FAIL: paging tables did not allocate\n");
        s_failed++;
    }
    static bool s_dispatch_built = false;
    if (!s_dispatch_built)
    {
        cpu_instructions(); /* once: a second build warns for every opcode */
        s_dispatch_built = true;
    }

    mms_write_physical_memory(0, OP_SAA_2, true);
    mms_write_physical_memory(1, OP_TRR_PID, true);
    mms_write_physical_memory(2, OP_SAA_3, true);
    mms_write_physical_memory(3, OP_JMP_0, true);
    mms_write_physical_memory(L1_START, OP_SAA_5, true);
    mms_write_physical_memory(L1_START + 1, OP_WAIT, true);
    mms_write_physical_memory(L1_START + 2, OP_JMP_0, true);

    g_reg->reg_STS = (uint16_t)(1u << STS_INTERRUPT_ON); /* level 0, interrupts on */
    g_reg->reg[1][_P] = L1_START;
    g_reg->reg_PCR[0] = PCR_L0;
    g_reg->reg_PCR[1] = (uint16_t)pcr_level1;
    gPIE = 0x0002; /* level 1 enabled; TRR PID with A = 2 asks for it */
    gPID = 0;
    gPC = 0;
    gA = 0;
    gDebuggerEnabled = true;
    debugger_install(); /* the CPU calls the debugger through CpuDebuggerHooks (cpu_types.h) */

    if (g_breakpoint_mgr)
    {
        bkpt_manager_clear();
    }
    bkpt_program_set(-1, -1, false);
    cpu_set_stop_reason(STOP_REASON_NONE);
    cpu_set_run_mode(CPU_RUNNING);
}

/* A call on level 0, paging off, interrupts off (the PLANC call of measured N100A line 13:
 * JPL I 5UTI4 at 000555, JPL I 5ERET at 000556, the routine came back at 000557):
 *   0: JPL *+10    L = 1
 *   1: JMP *+0     the word after the call (in PLANC: JPL I 5ERET, run by an ERRETURN)
 *   2: SAA 3
 *   3: JMP *+0
 *  10: SAA 5
 *  11: COPY AD1 SL DX   X = L + 1 (a skip return), or EXIT (back at L)
 *  12: COPY SX DP       P = X */
static void fixture_call(uint16_t return_op)
{
    fixture(PCR_L1);
    gPIE = 0;
    g_reg->reg_STS = 0;
    mms_write_physical_memory(0, OP_JPL_10, true);
    mms_write_physical_memory(1, OP_JMP_0, true);
    mms_write_physical_memory(2, OP_SAA_3, true);
    mms_write_physical_memory(3, OP_JMP_0, true);
    mms_write_physical_memory(010, OP_SAA_5, true);
    mms_write_physical_memory(011, return_op, true);
    mms_write_physical_memory(012, OP_COPY_SX_DP, true);
}

/* fixture_call with paging on, page table 0 (the PT field of PCR_L0 is 0), MMS-1, 16-bit
 * entries: page 0 -> physical page 0 (read, write, fetch; the program), page 1 (002000) ->
 * physical page 2, which holds 001234 in its first word, page 5 (012000) an entry with no
 * permission bits (not in memory). */
#define PTE_RWF (UINT32_C(7) << 29)
static void fixture_call_paged(void)
{
    fixture_call(OP_SKIP_RET);
    g_reg->reg_STS = (uint16_t)(1u << STS_PAGING_ON);
    mms_update_page_table_entry(0, 0, Four, PTE_RWF | 0);
    mms_update_page_table_entry(0, 1, Four, PTE_RWF | 2);
    mms_update_page_table_entry(0, 5, Four, 0);
    mms_write_physical_memory(2u << 10, 01234, true);
    gPGS = 0;
    gIID = 0;
    gPID = 0;
}

/* Step over the instruction at pc as the debugger front end does (next, instruction
 * granularity). The server is not connected: what it would send goes nowhere. */
static int step_over_from(uint16_t pc)
{
    static DAPServer s_server;
    memset(&s_server, 0, sizeof(s_server));
    s_server.current_command.context.step.granularity = DAP_STEP_GRANULARITY_INSTRUCTION;
    gPC = pc;
    return debugger_step_cpu(&s_server, STEP_OVER);
}

int main(void)
{
    printf("Breakpoint and step context tests\n");
    printf("=================================\n\n");

    /* ---- the first instruction of a level entered by a switch is checked ---- */
    fixture(PCR_L1);
    bkpt_manager_add(L1_START, BP_TYPE_INSTRUCTION, NULL, NULL, NULL);
    cpu_run(20);
    CHECK(cpu_get_stop_reason() == STOP_REASON_INSTRUCTION_BREAKPOINT,
          "breakpoint on the first instruction of level 1 stops");
    CHECK(gPIL == 1 && gPC == L1_START, "stopped on level 1 at 000100, before it ran");
    CHECK(g_reg->reg[1][_A] == 0, "SAA 5 on level 1 has not run");

    /* ---- a breakpoint of another program does not stop this one ---- */
    fixture(PCR_L1);
    bkpt_manager_add_ctx(L1_START, BP_TYPE_INSTRUCTION, NULL, NULL, NULL, 1, PCR_OTHER);
    cpu_run(20);
    CHECK(cpu_get_stop_reason() == STOP_REASON_NONE,
          "breakpoint with another PCR does not stop the program at the same address");
    CHECK(g_reg->reg[1][_A] == 5, "level 1 ran through the address");

    fixture(PCR_L1);
    bkpt_manager_add_ctx(L1_START, BP_TYPE_INSTRUCTION, NULL, NULL, NULL, 0, PCR_L1);
    cpu_run(20);
    CHECK(cpu_get_stop_reason() == STOP_REASON_NONE,
          "breakpoint for level 0 does not stop level 1 at the same address");

    fixture(PCR_L1 | 3); /* ring bits differ: the same program */
    bkpt_manager_add_ctx(L1_START, BP_TYPE_INSTRUCTION, NULL, NULL, NULL, 1, PCR_L1);
    cpu_run(20);
    CHECK(cpu_get_stop_reason() == STOP_REASON_INSTRUCTION_BREAKPOINT && gPIL == 1,
          "breakpoint with the program's level and PCR stops it, whatever its ring");

    /* ---- a user breakpoint follows the program of the session ---- */
    fixture(PCR_L1);
    bkpt_program_set(1, PCR_OTHER, false);
    bkpt_manager_add(L1_START, BP_TYPE_USER, NULL, NULL, NULL);
    cpu_run(20);
    CHECK(cpu_get_stop_reason() == STOP_REASON_NONE,
          "session program is another one: its breakpoint does not stop this program");

    fixture(PCR_L1);
    bkpt_program_set(-1, -1, true);
    bkpt_manager_add(L1_START, BP_TYPE_USER, NULL, NULL, NULL);
    cpu_run(20);
    int8_t pil = -1;
    int32_t pcr = -1;
    CHECK(cpu_get_stop_reason() == STOP_REASON_BREAKPOINT, "first stop with from-first-stop");
    CHECK(bkpt_program_get(&pil, &pcr) && pil == 1 && pcr == PCR_L1,
          "the session program is taken from the first stop");

    /* ---- a condition can name the program by PCR ---- */
    fixture(PCR_L1);
    bkpt_manager_add(L1_START, BP_TYPE_INSTRUCTION, "PCR == 2180", NULL, NULL); /* 004204 */
    cpu_run(20);
    CHECK(cpu_get_stop_reason() == STOP_REASON_INSTRUCTION_BREAKPOINT,
          "condition on PCR is true for the program");

    /* ---- a step of level 0 over a level switch ends on level 0 ---- */
    fixture(PCR_L1);
    cpu_run(1); /* SAA 2 */
    CHECK(gPIL == 0 && gPC == 1, "on level 0 before TRR PID");
    bkpt_manager_step_one_ctx(0, PCR_L0);
    cpu_run(20);
    CHECK(cpu_get_stop_reason() == STOP_REASON_STEP, "the step ends");
    CHECK(gPIL == 0 && gPC == 2, "step over TRR PID ends on level 0 at word 2");
    CHECK(g_reg->reg[1][_A] == 5, "level 1 ran during the step");
    CHECK(gA == 2, "SAA 3 on level 0 has not run yet");

    /* ---- a step with no program follows the CPU, as before ---- */
    fixture(PCR_L1);
    cpu_run(1);
    bkpt_manager_step_one();
    cpu_run(20);
    CHECK(cpu_get_stop_reason() == STOP_REASON_STEP && gPIL == 1 && gPC == L1_START,
          "a step with no program ends on the next instruction the CPU runs");

    /* ---- step over a call: the program comes back one word after the link ---- */
    fixture_call(OP_SKIP_RET);
    CHECK(step_over_from(0) == 0, "step over the JPL is armed");
    cpu_run(20);
    CHECK(cpu_get_stop_reason() == STOP_REASON_STEP, "step over a skip-return call ends");
    CHECK(gPC == 2 && gA == 5, "it ends at word 2, after the routine ran (SAA 5)");
    cpu_set_stop_reason(STOP_REASON_NONE);
    cpu_set_run_mode(CPU_RUNNING);
    gPC = 1; /* the word after the call, a JMP *+0 here: a temporary left there stops it */
    cpu_run(20);
    CHECK(cpu_get_stop_reason() == STOP_REASON_NONE,
          "no temporary breakpoint is left at the link after the step ended");

    /* ---- step over a call: the program comes back at the link (EXIT) ---- */
    fixture_call(OP_EXIT);
    CHECK(step_over_from(0) == 0, "step over the JPL is armed");
    cpu_run(20);
    CHECK(cpu_get_stop_reason() == STOP_REASON_STEP && gPC == 1 && gA == 5,
          "step over a call that returns with EXIT ends at the link, word 1");
    cpu_set_stop_reason(STOP_REASON_NONE);
    cpu_set_run_mode(CPU_RUNNING);
    gPC = 2;
    cpu_run(20);
    CHECK(cpu_get_stop_reason() == STOP_REASON_NONE,
          "no temporary breakpoint is left one word after the link");

    /* ---- step over a call, a user breakpoint inside the routine ends the step (BUGS.md D3) ---- */
    fixture_call(OP_SKIP_RET);
    bkpt_manager_add(010, BP_TYPE_USER, NULL, NULL, NULL);
    CHECK(step_over_from(0) == 0, "step over the JPL is armed");
    cpu_run(20);
    CHECK(cpu_get_stop_reason() == STOP_REASON_BREAKPOINT && gPC == 010 && gA == 0,
          "the user breakpoint at word 10 in the routine ends the step before SAA 5");
    cpu_set_stop_reason(STOP_REASON_NONE);
    cpu_set_run_mode(CPU_RUNNING);
    cpu_run(20); /* continue: the routine comes back to word 2, then JMP *+0 at word 3 */
    CHECK(cpu_get_stop_reason() == STOP_REASON_NONE,
          "continue after the breakpoint does not stop at a temporary breakpoint of the step");
    CHECK(gPC == 3 && gA == 3, "the program ran on through word 2 to the JMP at word 3");

    /* ---- setBreakpoints of one source keeps the breakpoints of another (BUGS.md D6) ---- */
    fixture_call(OP_SKIP_RET);
    bkpt_manager_add(010, BP_TYPE_USER, NULL, NULL, NULL);
    bkpt_manager_set_source(010, "/src/B.PLNC");
    bkpt_manager_add(2, BP_TYPE_USER, NULL, NULL, NULL);
    bkpt_manager_set_source(2, "/src/A.PLNC");
    bkpt_manager_clear_source("/src/A.PLNC"); /* the request for A, with no breakpoints */
    cpu_run(20);
    CHECK(cpu_get_stop_reason() == STOP_REASON_BREAKPOINT && gPC == 010,
          "the breakpoint of B.PLNC at word 10 is still armed after A.PLNC's were cleared");
    cpu_set_stop_reason(STOP_REASON_NONE);
    cpu_set_run_mode(CPU_RUNNING);
    cpu_run(20);
    CHECK(cpu_get_stop_reason() == STOP_REASON_NONE, "the breakpoint of A.PLNC at word 2 is gone");

    /* ---- [address] in a condition: no guest fault, an error for an absent page (D11) ---- */
    fixture_call_paged();
    bkpt_manager_add(010, BP_TYPE_INSTRUCTION, "[012000] == 0", NULL, NULL);
    cpu_run(20);
    printf("  absent page: PGS=%06o IID=%06o stop=%d P=%06o A=%06o\n", gPGS, gIID,
           (int)cpu_get_stop_reason(), gPC, gA);
    CHECK(gPGS == 0, "a condition reading an absent page leaves PGS as it was");
    CHECK(gIID == 0, "a condition reading an absent page raises no internal interrupt");
    CHECK(cpu_get_stop_reason() == STOP_REASON_NONE,
          "the condition is an error (the page is absent), so it does not stop as if [P] were 0");
    CHECK(gPC == 3 && gA == 3, "the program ran on to the JMP at word 3");
    {
        const char *err = NULL;
        gPGS = 0;
        gIID = 0;
        (void)expr_eval_value("[012000]", &err);
        CHECK(err != NULL && strcmp(err, "address is not in memory or not in the page table") == 0,
              "evaluating [012000] outside cpu_run returns (no longjmp) with the error text");
        CHECK(gPGS == 0 && gIID == 0, "an evaluate of the absent page leaves PGS and IID");
    }

    fixture_call_paged();
    bkpt_manager_add(010, BP_TYPE_INSTRUCTION, "[02000] == 01234", NULL, NULL);
    cpu_run(20);
    CHECK(cpu_get_stop_reason() == STOP_REASON_INSTRUCTION_BREAKPOINT && gPC == 010,
          "a condition comparing a mapped word (002000 -> physical 004000) equal stops");
    CHECK(gPGS == 0 && gIID == 0, "reading a mapped word leaves PGS and IID");

    printf("\n%d checks, %d failed\n", s_checks, s_failed);
    mms_destroy_paging_tables();
    return s_failed ? 1 : 0;
}
