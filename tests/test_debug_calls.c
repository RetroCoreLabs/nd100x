/*
 * test_debug_calls.c - what the debugger keeps in the CPU: whose turn it is, the open calls, the
 *                      hit conditions.
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * The same through a debug client and a running machine: tests/dap_debugger.py. Here the cases that
 * need an order of events a running machine gives only now and then, or many calls:
 *   - a debugger that takes its request back just before the CPU thread grants it does not leave the
 *     CPU standing with nobody to let it go on;
 *   - a call is closed by the return to its link or one word after it, also with inner calls of the
 *     same routine, and not by a return of another program on the same level;
 *   - which hit conditions are read, and which are refused;
 *   - a condition is read without the values of now.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cpu_calls.h"
#include "cpu_types.h"
#include "expr_eval.h"

// clang-format off
#define OP_JPL     0134010  /* JPL, P-relative */
#define OP_EXIT    0146142  /* COPY SL DP */
#define OP_COPY_AP 0146152  /* COPY SA DP */
#define OP_COPY_AL 0146154  /* COPY SA DL: not a jump */
#define OP_JMP     0124005  /* JMP, P-relative */
#define OP_JMP_I   0125005  /* JMP I */
#define OP_JAZ     0131005  /* JAZ, a conditional jump */
#define PCR_ONE    0000000
#define PCR_TWO    0021600
// clang-format on

static int s_failed = 0;
static int s_checks = 0;

#define CHECK(cond, msg)                                                                           \
    do                                                                                             \
    {                                                                                              \
        s_checks++;                                                                                \
        if (!(cond))                                                                               \
        {                                                                                          \
            printf("  FAIL: %s (%s:%d)\n", (msg), __FILE__, __LINE__);                             \
            s_failed++;                                                                            \
        }                                                                                          \
    } while (0)

/* The instruction at pc has run on a level and P is now "to". */
static void ran(int pil, uint16_t pc, uint16_t operand, uint16_t to)
{
    g_reg->reg[pil][_P] = to;
    cpu_calls_follow(pc, pil, operand);
}

static void test_turns(void)
{
    cpu_set_debugger_request_pause(true);
    CHECK(cpu_get_debugger_request_pause() && !cpu_get_debugger_control_granted(), "asked");
    cpu_set_debugger_control_granted(true);
    CHECK(cpu_get_debugger_request_pause() && cpu_get_debugger_control_granted(), "granted");
    cpu_set_debugger_request_pause(true); /* a second wait inside the first */
    CHECK(cpu_get_debugger_control_granted(), "asked again, it stays granted");
    cpu_set_debugger_request_pause(false);
    cpu_set_debugger_control_granted(false);
    CHECK(!cpu_get_debugger_request_pause() && !cpu_get_debugger_control_granted(), "given back");

    /* The CPU thread has seen the request; the debugger takes it back; the CPU thread grants. */
    cpu_set_debugger_request_pause(true);
    CHECK(cpu_get_debugger_request_pause(), "the CPU thread sees the request");
    cpu_set_debugger_request_pause(false);
    cpu_set_debugger_control_granted(false);
    cpu_set_debugger_control_granted(true);
    CHECK(!cpu_get_debugger_control_granted(), "a request taken back is not granted any more");
    cpu_set_debugger_request_pause(false);
    cpu_set_debugger_control_granted(false);
}

static void test_calls(void)
{
    CpuCall call;
    g_reg->reg_PCR[0] = PCR_ONE;
    cpu_calls_reset(true);
    CHECK(cpu_calls_none(0) && !cpu_calls_innermost(0, PCR_ONE, &call),
          "at the start no call is open");

    /* 000010 calls a routine that calls itself at 000036, twice */
    const uint64_t outer = cpu_calls_next_number();
    ran(0, 010, OP_JPL, 030);
    const uint64_t middle = cpu_calls_next_number();
    ran(0, 036, OP_JPL, 030);
    const uint64_t inner = cpu_calls_next_number();
    ran(0, 036, OP_JPL, 030);
    CHECK(!cpu_calls_none(0) && cpu_calls_innermost(0, PCR_ONE, &call) && call.number == inner &&
              call.link == 037,
          "the innermost call");
    ran(0, 031, OP_COPY_AL, 037);
    CHECK(cpu_calls_open_from(0, PCR_ONE, inner),
          "a register operation that does not write P closes nothing");
    ran(0, 035, OP_JMP, 037);
    CHECK(cpu_calls_open_from(0, PCR_ONE, inner),
          "a plain JMP past its own JPL, in a routine that calls itself, closes nothing");
    ran(0, 042, OP_EXIT, 037);
    CHECK(!cpu_calls_open_from(0, PCR_ONE, inner) && cpu_calls_open_from(0, PCR_ONE, middle),
          "the first return closes the inner call only");
    ran(0, 042, OP_COPY_AP, 040);
    CHECK(!cpu_calls_open_from(0, PCR_ONE, middle) && cpu_calls_open_from(0, PCR_ONE, outer),
          "a return one word after the link closes a call");
    ran(0, 042, OP_JMP_I, 011);
    CHECK(cpu_calls_none(0), "a return with JMP I; no call is open");

    /* a return to the outermost caller closes the calls inside it */
    ran(0, 010, OP_JPL, 030);
    ran(0, 036, OP_JPL, 030);
    ran(0, 042, OP_EXIT, 011);
    CHECK(cpu_calls_none(0), "a return past an inner call closes that too");

    /* a routine that goes back with a jump to a fixed address */
    ran(0, 010, OP_JPL, 030);
    ran(0, 033, OP_JMP, 035);
    CHECK(!cpu_calls_none(0), "a jump inside the routine closes nothing");
    ran(0, 035, OP_JMP, 011);
    CHECK(cpu_calls_none(0), "a plain JMP to the link closes the call");
    ran(0, 010, OP_JPL, 030);
    ran(0, 035, OP_JAZ, 012);
    CHECK(cpu_calls_none(0), "a conditional jump to one word after the link closes the call");
    ran(0, 010, OP_JPL, 030);
    ran(0, 032, OP_JPL, 0100);
    ran(0, 0105, OP_JMP, 033);
    CHECK(cpu_calls_innermost(0, PCR_ONE, &call) && call.link == 011,
          "a plain JMP closes the innermost call and not the one outside it");
    ran(0, 042, OP_EXIT, 011);
    ran(0, 010, OP_JPL, 011);
    CHECK(cpu_calls_none(0), "a JPL to the word after it leaves no call open");
    ran(0, 010, OP_JPL, 012);
    CHECK(!cpu_calls_none(0), "a routine that starts one word after the link is called");
    ran(0, 015, OP_JMP, 012);
    CHECK(!cpu_calls_none(0), "a jump back to its start closes nothing");
    ran(0, 016, OP_JMP, 011);
    CHECK(cpu_calls_none(0), "and a jump to the link closes the call");

    /* another program on the same level, and another level */
    ran(0, 010, OP_JPL, 030);
    g_reg->reg_PCR[0] = PCR_TWO;
    ran(0, 010, OP_JPL, 030);
    ran(1, 010, OP_JPL, 030);
    ran(0, 042, OP_EXIT, 011);
    CHECK(cpu_calls_innermost(0, PCR_ONE, &call) && !cpu_calls_innermost(0, PCR_TWO, &call),
          "a return closes a call of its own program");
    CHECK(cpu_calls_innermost(1, PCR_ONE, &call), "and none of another level");

    /* more calls than are kept, and a program that was not followed from its start */
    g_reg->reg_PCR[0] = PCR_ONE;
    cpu_calls_reset(true);
    for (uint16_t i = 0; i < 300; i++)
    {
        ran(0, (uint16_t)(01000 + (i * 2)), OP_JPL, 030);
    }
    for (uint16_t i = 300; i-- > 0;)
    {
        ran(0, 042, OP_EXIT, (uint16_t)(01001 + (i * 2)));
    }
    CHECK(!cpu_calls_innermost(0, PCR_ONE, &call), "300 calls and 300 returns");
    CHECK(!cpu_calls_none(0), "calls were dropped: that none is open is not certain");
    cpu_calls_reset(false);
    CHECK(!cpu_calls_none(0), "not followed from the start: that none is open is not certain");
}

static bool reads(const char *text, BkptHitOp op, uint32_t count)
{
    BkptHitRule r = {HIT_LESS, 12345};
    return bkpt_hit_condition_read(text, &r) && r.op == op && r.count == count;
}

static void test_conditions(void)
{
    BkptHitRule r;
    CHECK(reads(NULL, HIT_ALWAYS, 0) && reads(" ", HIT_ALWAYS, 0), "no hit condition");
    CHECK(reads("3", HIT_EQUAL, 3) && reads(" == 3 ", HIT_EQUAL, 3) && reads("=3", HIT_EQUAL, 3),
          "N");
    CHECK(reads(">=3", HIT_AT_LEAST, 3) && reads("> 3", HIT_MORE, 3), ">= N, > N");
    CHECK(reads("<=3", HIT_AT_MOST, 3) && reads("< 3", HIT_LESS, 3), "<= N, < N");
    CHECK(reads("%3", HIT_EVERY, 3), "% N");
    static const char *const bad[] = {"0",   "x",    "3x",         "-1", ">",
                                      "% 0", "=> 3", "4294967296", "3 4"};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
    {
        CHECK(!bkpt_hit_condition_read(bad[i], &r), bad[i]);
    }

    gA = 0;
    const char *err = NULL;
    (void)expr_eval_condition("5 / A == 1", &err);
    CHECK(err != NULL, "a division by A, which is 0 now, has no value");
    CHECK(expr_eval_check("5 / A == 1") == NULL, "but it can be read");
    CHECK(expr_eval_check("[X + 1] % A > 2 && PIL == 1") == NULL, "a long one can be read");
    CHECK(expr_eval_check("A eq 1") != NULL && expr_eval_check("(A == 1") != NULL &&
              expr_eval_check("5 / 0 + NOREG") != NULL && expr_eval_check("") != NULL,
          "and these cannot");
}

int main(void)
{
    test_turns();
    test_calls();
    test_conditions();
    printf("%d checks, %d failed\n", s_checks, s_failed);
    return s_failed ? 1 : 0;
}
