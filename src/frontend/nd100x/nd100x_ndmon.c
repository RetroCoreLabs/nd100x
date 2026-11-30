/*
 * nd100x_ndmon.c - monitor calls through ndmonlib, in shell mode only (nd100x_ndmon.h).
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * The MON instruction (opcode_mon_monitor_call, src/cpu/cpu_instr.c) calls the handler set with
 * cpu_set_mon_handler(). It is set here and only here, and only when nd100x runs in shell mode;
 * in normal execution it stays NULL and MON traps to level 14 for SINTRAN.
 *
 * At the MON, P already points at the next word (the CPU moves P before it runs an instruction,
 * src/cpu/cpu.c). The registers of the current level go into MonNd100 as the program had them;
 * mon_nd100_dispatch runs the generated fetch, the shared work part and the generated return;
 * the registers come back, and a skip return moves P one word further (P+2 from the MON).
 *
 * Memory: the program's own space by 16-bit word address, read and written as a data operand
 * is (cpu_memory_read / cpu_memory_write with the alternative page table, like LDA and STA),
 * so the page table the program runs on is used.
 */
#include "nd100x_ndmon.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cpu_types.h"

#ifdef ND100X_WITH_NDMON
#include <ndmon/mon.h>
#include <ndmon/mon_calling.h>
#include <ndmon/mon_command.h>
#include <ndmon/mon_config.h>
#include <ndmon/mon_file_table.h>
#include <ndmon/mon_terminal_types.h>
#endif

bool nd100x_ndmon_available(void)
{
#ifdef ND100X_WITH_NDMON
    return true;
#else
    return false;
#endif
}

/* Ends the run: the program stops, the reason is printed on stderr (the terminal output of
 * the program stays on the console, unmixed). ndmonlib's halt reasons already name the call
 * ("MON 0B: no ND-100 calling form ..."); the reasons given here name it in the same form. */
static void ndmon_stop(uint16_t mon_number, const char *why, bool names_call)
{
    if (names_call)
    {
        fprintf(stderr, "\n[STOP] %s\n", why ? why : "stopped");
    }
    else
    {
        fprintf(stderr, "\n[STOP] MON %oB: %s\n", (unsigned)mon_number, why);
    }
    /* The registers as the program had them at the MON (the call's parameters on the ND-100),
     * and P of the MON: what a call that is not carried out yet was asked to do. */
    fprintf(stderr, "[STOP] at P=%06o: A=%06o D=%06o T=%06o X=%06o B=%06o L=%06o\n",
            (unsigned)(uint16_t)(gPC - 1u), (unsigned)gA, (unsigned)gD, (unsigned)gT, (unsigned)gX,
            (unsigned)gB, (unsigned)gL);
    fflush(stderr);
    cpu_set_run_mode(CPU_SHUTDOWN);
}

#ifdef ND100X_WITH_NDMON

static uint16_t ndmon_read_word(void *cpu, uint16_t word_addr)
{
    (void)cpu;
    return cpu_memory_read(word_addr, true);
}

static void ndmon_write_word(void *cpu, uint16_t word_addr, uint16_t val)
{
    (void)cpu;
    cpu_memory_write(val, word_addr, true, WRITEMODE_WORD);
}

/* The console ndmonlib writes the program's terminal bytes to, and reads them from once
 * nd100x_ndmon_set_input has given the input side (1B InByte). */
static ConsoleIO s_console;
static Nd100xNdmonInputEnded s_input_ended;

static void ndmon_mon_handler(uint16_t mon_number)
{
    /* MON 33B and 34B change the CPU's page-table registers, which only the machine holds;
     * they are done there (mms_alt_page_table, src/cpu/cpu_mms.c, with the manual text). */
    if (mon_number == 033u || mon_number == 034u)
    {
        mms_alt_page_table(mon_number == 033u);
        return;
    }

    MonContext ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.mon_number = mon_number;
    ctx.instruction_address = (uint16_t)(gPC - 1u);
    ctx.return_address = gPC;

    MonNd100 c;
    memset(&c, 0, sizeof c);
    c.a = gA;
    c.d = gD;
    c.t = gT;
    c.x = gX;
    c.l = gL;
    c.b = gB;
    c.read_word = ndmon_read_word;
    c.write_word = ndmon_write_word;

    (void)mon_nd100_dispatch(&ctx, &c);

    if (ctx.halt_requested)
    {
        ndmon_stop(mon_number, ctx.halt_reason, ctx.halt_reason != NULL);
        return;
    }
    if (ctx.wait_requested)
    {
        /* Nothing typed yet (1B on the terminal): SINTRAN suspends the program at the call
         * ("the program waits if there is no bytes in the input buffer", manual 1B). Here the
         * call is not committed (ndmonlib wrote no register back) and P goes back to the MON,
         * so the CPU makes the call again; between the tries the machine loop goes on, and the
         * keyboard and telnet bytes reach the terminal card, where the next try finds them.
         * With no input side, or when no byte can come any more, the run stops by name. */
        if (s_console.read_char == NULL)
        {
            ndmon_stop(mon_number, "the call waits for input; this shell has no terminal input", false);
            return;
        }
        if (s_input_ended && s_input_ended(s_console.context))
        {
            char why[96];
            snprintf(why, sizeof why, "the program waits for input on device %oB and the input has ended",
                     (unsigned)ctx.wait_device);
            ndmon_stop(mon_number, why, false);
            return;
        }
        gPC = (uint16_t)ctx.instruction_address; /* the MON again */
        return;
    }
    if (ctx.break_requested)
    {
        ndmon_stop(mon_number, "break requested by the call", false);
        return;
    }

    gA = c.a;
    gD = c.d;
    gT = c.t;
    gX = c.x;
    gL = c.l;
    gB = c.b;
    if (c.skip == 1)
    {
        gPC++; /* the skip return: on at P+2 from the MON */
    }
}

bool nd100x_ndmon_enable(Nd100xNdmonWriteChar write_char, void *ctx, const char *files_root,
                         const char *user)
{
    mon_init();
    mon_file_table_init();
    if (files_root && files_root[0])
    {
        mon_config_set_sintran_root(files_root);
    }
    mon_config_set_current_user((user && user[0]) ? user : "SYSTEM");
    mon_vtm_invalidate(); /* the VTM file is looked for under this root and user */
    if (write_char)
    {
        memset(&s_console, 0, sizeof s_console);
        s_console.context = ctx;
        s_console.write_char = write_char;
        mon_file_table_set_console(&s_console);
    }
    else
    {
        mon_file_table_set_console(NULL);
    }
    s_input_ended = NULL;
    cpu_set_mon_handler(ndmon_mon_handler);
    /* At the end of the run: each SINTRAN command the program asked for through MON 70B, with
     * a count and what was done (ndmonlib mon_command_summary; nothing when there was none). */
    static bool s_summary_registered = false;
    if (!s_summary_registered)
    {
        s_summary_registered = true;
        atexit(mon_command_summary);
    }
    return true;
}

void nd100x_ndmon_set_input(Nd100xNdmonReadChar read_char, Nd100xNdmonCharAvailable char_available,
                            Nd100xNdmonInputEnded input_ended)
{
    s_console.read_char = read_char;
    s_console.char_available = char_available;
    s_input_ended = input_ended;
}

/* The own terminal: device 1 (and 0), as 16B and 17B take it (ndmonlib mon_16B). */
#define ND100X_OWN_TERMINAL 1u

void nd100x_ndmon_set_terminal_type(int argc, char **argv)
{
    /* This shell splits a line at spaces only; SINTRAN separates parameters with commas, and
     * the manual's example is ",,53" (default terminal, type 53). The type is what follows the
     * last comma of the last word. */
    char *v[2];
    int n = argc;
    if (argc >= 2)
    {
        char *last = argv[argc - 1];
        char *comma = strrchr(last, ',');
        v[0] = argv[0];
        v[1] = comma ? comma + 1 : last;
        n = (v[1][0] != '\0') ? 2 : 1;
        mon_shell_set_terminal_type(stdout, n, v, ND100X_OWN_TERMINAL);
        return;
    }
    mon_shell_set_terminal_type(stdout, n, argv, ND100X_OWN_TERMINAL);
}

void nd100x_ndmon_get_terminal_type(void)
{
    mon_shell_get_terminal_type(stdout, ND100X_OWN_TERMINAL);
}

#else /* no ndmonlib in this build */

void nd100x_ndmon_set_terminal_type(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    printf("This nd100x was built without ndmonlib (external/ndmonlib is not checked out); "
           "there are no terminal types.\n");
}

void nd100x_ndmon_get_terminal_type(void)
{
    nd100x_ndmon_set_terminal_type(0, NULL);
}

void nd100x_ndmon_set_input(Nd100xNdmonReadChar read_char, Nd100xNdmonCharAvailable char_available,
                            Nd100xNdmonInputEnded input_ended)
{
    (void)read_char;
    (void)char_available;
    (void)input_ended;
}


static void ndmon_mon_handler(uint16_t mon_number)
{
    ndmon_stop(mon_number, "this nd100x was built without ndmonlib (external/ndmonlib is not "
                           "checked out), so shell mode cannot run monitor calls",
               false);
}

bool nd100x_ndmon_enable(Nd100xNdmonWriteChar write_char, void *ctx, const char *files_root,
                         const char *user)
{
    (void)write_char;
    (void)ctx;
    (void)files_root;
    (void)user;
    cpu_set_mon_handler(ndmon_mon_handler); /* MON stops by name; never level 14 here */
    return false;
}

#endif

void nd100x_ndmon_disable(void)
{
    cpu_set_mon_handler(NULL);
}
