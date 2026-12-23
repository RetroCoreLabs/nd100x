/*
 * nd100x_ndmon.h - monitor calls through ndmonlib, in shell mode only.
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * With SINTRAN booted, the MON instruction traps to level 14 and SINTRAN answers it, as on
 * the real machine. Only `nd100x --shell` / `--monitor` (an ND-100 program run with no
 * SINTRAN) sends MON to ndmonlib, through the generated ND-100 dispatch of
 * external/ndmonlib (mon_nd100_dispatch: an array indexed by the call number, the generated
 * fetch from the registers, the shared work part, the generated return - the skip, or the
 * error in A). A call with no ND-100 calling form stops the program by name.
 *
 * Design: nd-lang docs/design-nd100-monitor-frontend.md, plan step M6 of
 * nd-lang docs/plan-monitor-calls.md.
 */
#ifndef ND100X_NDMON_H
#define ND100X_NDMON_H

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdint.h>

#ifdef ND100X_WITH_NDMON
#include <ndmon/mon_wait.h>
#endif

struct MonSession;

/* The context of nd100_mon_glue_call (library nd100_mon, docs/RUN-PROGRAM-LIBRARY.md). */
typedef struct Nd100MonGlue {
    struct MonSession *session; /* the session the calls are made for; NULL: the console session */
    int collect_stop;           /* 1: the stop notice goes into stop_text, not to stderr */
    char stop_text[4096];       /* the stop notice of the call that stopped the program */
    struct Nd100Cpu *cpu;       /* the CPU the calls are for; nd100_run_execute sets it. NULL: the one
                                 * the calling thread works with. The glue binds it for the call. */
    int fault;                  /* the call was stopped since it read or wrote memory the program
                                 * does not have */
    int program_ended;          /* the last halt was the program's own end (MON 0B, or 70B
                                 * starting another program), as Nd500MonGlue has it */
    int input_ended;            /* the program was stopped since it waits for input that cannot
                                 * come */
    int user_break;             /* the last halt was ESCAPE in 1B, 310B or 503B (MonContext.user_break) */
    /* The call waits for input and has not been committed (P is back at its MON): the wait of
     * the session's console, for the thread that runs the program. nd100_run_execute makes it,
     * after the handler has returned. NULL: no wait to make. The handler sets it; it is not
     * made on the handler's thread, which a host may share between its programs. */
    int (*wait)(void *wait_context); /* 1 input is there, 0 none can come any more */
    void *wait_context;
    uint16_t wait_mon;               /* the MON that waits, and the device */
    uint32_t wait_device;
#ifdef ND100X_WITH_NDMON
    MonWaitState call_wait;          /* a call's own wait (ndmonlib mon_wait.h); nd100_run_execute
                                      * makes it */
#endif
} Nd100MonGlue;

/* The wait above gave 0: stop the program by name ("... the input has ended"). Makes no ndmonlib
 * call. */
void nd100_mon_glue_input_ended(Nd100MonGlue *glue);

/* A stop by name outside any MON call (the run library's poll after a slice, when ndmonlib asked
 * for a halt): why is the whole text. Makes no ndmonlib call. */
void nd100_mon_glue_stop_named(Nd100MonGlue *glue, const char *why);

/* The stop reason in lines of at most ND100X_STOP_COLUMNS characters, each starting "[STOP] ", broken
 * at a space (a word longer than a line is cut where the line is full). The consoles are 80 columns
 * wide; a longer line was cut off at the edge of the screen and the end of the reason was lost. */
#define ND100X_STOP_COLUMNS 80u
static inline void nd100x_stop_wrap(const char *text, void (*line)(void *arg, const char *s), void *arg)
{
    static const char prefix[] = "[STOP] ";
    const size_t room = ND100X_STOP_COLUMNS - (sizeof prefix - 1u);
    char out[ND100X_STOP_COLUMNS + 1u];
    while (*text == ' ')
    {
        text++;
    }
    do
    {
        size_t n = strlen(text);
        if (n > room)
        {
            n = room;
            while (n > 0u && text[n] != ' ')
            {
                n--;
            }
            if (n == 0u)
            {
                n = room;
            }
        }
        (void)snprintf(out, sizeof out, "%s%.*s", prefix, (int)n, text);
        line(arg, out);
        text += n;
        while (*text == ' ')
        {
            text++;
        }
    } while (*text != '\0');
}


/* The monitor-call log of the console session (--mon-log=FILE, [runtime] mon_log = FILE): every
 * call of the program, its registers in and out, the words it read and wrote and its return, as
 * ndmonlib writes it (mon_call_log.h). Call after nd100x_ndmon_enable. 0: on; -1: the file could
 * not be made or the log not switched on; without ndmonlib in the build: -1. */
int nd100x_ndmon_call_log(const char *path);

/* The MON handler with a context (CpuMonHandlerCtx): the CPU's registers into ndmonlib's call
 * and back. context is an Nd100MonGlue*, or NULL (the console session, notices on stderr).
 * sintranx gives its own handler and calls this one on its SINTRAN thread. */
void nd100_mon_glue_call(void *context, uint16_t mon_number);

/* A protect violation the program stopped at, given to SINTRAN III's level 14 routine as ndmonlib
 * has it (mon_nd100_protect_violation: a write into a page of the program's reentrant segment gives
 * the program its own copy of the page). pgs: the page status register of the fault
 * (cpu_get_memory_fault_pgs). 1: done, the instruction is to run again (cpu_memory_fault_restart);
 * 0: not that case, the program is ended; -1: that case and it could not be done, why says what.
 * Without ndmonlib in the build: 0. On the thread that owns the SINTRAN state (the run library's
 * mon_enter). */
int nd100_mon_glue_protect_violation(Nd100MonGlue *glue, uint16_t pgs, char *why, size_t why_max);

/* A page fault the program stopped at, given to SINTRAN III's level 14 routine as ndmonlib has it
 * (mon_nd100_page_fault: a page in no active segment of the program after MON 205B function 0 made
 * the debugger data segment its first one). pgs as above; at: the P the fault stopped at
 * (cpu_get_memory_fault_stop). 1: the program is ended with ERROR 14, text holds the terminal lines;
 * 0: not that case (the program stops as before); -1: that case and not measured, why says what.
 * Without ndmonlib in the build: 0. On the thread that owns the SINTRAN state. */
int nd100_mon_glue_page_fault(Nd100MonGlue *glue, uint16_t pgs, uint16_t at, char *text, size_t text_max,
                              char *why, size_t why_max);

/* Where ndmonlib writes the terminal bytes of a program (2B, 22B, 162B to the own terminal):
 * called once per byte. NULL leaves ndmonlib's own console (stdout). */
typedef void (*Nd100xNdmonWriteChar)(void *ctx, int ch);

/* The program's terminal input, with the ctx given to nd100x_ndmon_enable: read_char takes one
 * byte that has come in (-1 when none has), char_available says whether one has, and
 * input_ended says that no byte can ever come again (stdin ended, no telnet). */
typedef int (*Nd100xNdmonReadChar)(void *ctx);
typedef bool (*Nd100xNdmonCharAvailable)(void *ctx);
typedef bool (*Nd100xNdmonInputEnded)(void *ctx);
/* The bytes typed and not read yet, without taking them: up to max copied to out, oldest
 * first; returns how many there are (ndmonlib ConsoleIO peek_waiting). */
typedef size_t (*Nd100xNdmonPeekInput)(void *ctx, uint8_t *out, size_t max);

/* Give shell mode its terminal input (after nd100x_ndmon_enable). A call that reads the terminal
 * (1B) with nothing typed waits: the MON is made again until a byte has come; when input_ended
 * says none can come, the run stops by name. With no input set, a wait stops the run by name.
 * peek_input lets a call that waits for a whole line (310B, 1B after an empty wait) look at the
 * bytes typed without taking them; NULL: those calls read what has come, as before. read_char gives
 * the byte as the terminal card does, with its even parity bit. */
void nd100x_ndmon_set_input(Nd100xNdmonReadChar read_char, Nd100xNdmonCharAvailable char_available,
                            Nd100xNdmonInputEnded input_ended, Nd100xNdmonPeekInput peek_input);

/*
 * Turns shell mode on: from now on every MON instruction, on every level, goes to ndmonlib
 * instead of trapping to level 14. Call it only for --shell / --monitor.
 *   files_root  ndmonlib's SINTRAN root (the users root, one folder per user); NULL = unchanged
 *   user        the SINTRAN user the program runs as; NULL = SYSTEM
 * Returns false when this nd100x was built without ndmonlib; MON then stops the program and
 * says so (it never falls back to level 14 in shell mode, where no SINTRAN is there to answer).
 */
bool nd100x_ndmon_enable(Nd100xNdmonWriteChar write_char, void *ctx, const char *files_root,
                         const char *user);

/* Turns shell mode off again: MON traps to level 14 as in normal execution. */
void nd100x_ndmon_disable(void);

/* True when this nd100x was built with ndmonlib (external/ndmonlib checked out). */
bool nd100x_ndmon_available(void);


/* The list SET-TERMINAL-TYPE without a type printed before it was SINTRAN III's: the types of the
 * VTM file (the shell's SHELL-TERMINAL-TYPES). */
void nd100x_ndmon_terminal_types(void);

/* True: the shell's command lines go through ndmonlib's list (nd100x_ndmon_enable was called in a
 * build with ndmonlib). */
bool nd100x_ndmon_commands_on(void);

/* Reads the answer to a question of a command: prints prompt, reads one line (not echoed when
 * secret). The text is malloc'ed; NULL: the input has ended. */
typedef char *(*Nd100xNdmonAsk)(const char *prompt, bool secret);

/* The shell commands SET-TERMINAL-TYPE and GET-TERMINAL-TYPE when the shell's lines do not go
 * through ndmonlib's list (nd100x_ndmon_commands_on false): line is the whole command line as
 * typed, read by ndmonlib's @ prompt layer (mon_command_begin), the same reading as SINTRAN III's
 * CSTTY (SET-TERMINAL-TYPE,,103 and SET-TERMINAL-TYPE ,103 set the own terminal; ndmonlib BUGS
 * M101); ask reads the answer to TERMINAL TYPE: and the other questions. The type is the own
 * terminal's (device 1), where MON 16B and 17B read and write it. Without ndmonlib in the build
 * they say so and do nothing. */
void nd100x_ndmon_set_terminal_type(const char *line, Nd100xNdmonAsk ask);
void nd100x_ndmon_get_terminal_type(const char *line, Nd100xNdmonAsk ask);

typedef enum
{
    ND100X_COMMAND_DONE,    /* carried out, or refused with SINTRAN III's text */
    ND100X_COMMAND_HELP,    /* HELP was carried out: the shell adds its own commands */
    ND100X_COMMAND_LOGOUT,  /* LOGOUT was carried out: nobody is logged in */
    ND100X_COMMAND_OWN,     /* the shell's own command own_index */
    ND100X_COMMAND_START,   /* load and start the program file path, command line args */
    ND100X_COMMAND_REFUSED, /* not carried out; said by name on stdout */
    ND100X_COMMAND_MODE     /* MODE: ndmonlib opened a batch job; its lines come from
                             * nd100x_ndmon_job_next */
} Nd100xCommandResult;

/* MODE as SINTRAN III runs it (ndmonlib mon_mode.h, as nd500x's shell): true while a job runs. */
bool nd100x_ndmon_job_running(void);

/* The next line of the running job into line, to be carried out as if typed at the @ prompt (ndmonlib
 * echoes it). While a job runs its console is the job's: commands write there, a program started from
 * it reads the job's next lines, and a question is answered by the next line. Returns 0 when no job
 * is left: then the shell's console is back. A form that was not measured is said by name. */
int nd100x_ndmon_job_next(char *line, size_t max);

typedef struct
{
    size_t own_index;
    char path[1024];
    char args[256];
} Nd100xCommand;

/* One line at the @ prompt: SINTRAN III's commands as ndmonlib carries them out (its
 * mon_command_line.h), else the shell's own (full names in capitals), else a program by name. */
Nd100xCommandResult nd100x_ndmon_command(const char *line, const char *const *own, size_t own_count,
                                         Nd100xNdmonAsk ask, Nd100xCommand *out);

/* 0, or the index + 1 of an own name that fits a SINTRAN III command and could not be reached. */
size_t nd100x_ndmon_own_clash(const char *const *own, size_t own_count);

/* SHELL-PARITY: the shell's own command, not SINTRAN's. argv[0] is the command word, argv[1]
 * ADD, STRIP, CHECK, COPY-IN, COPY-OUT, FLAG or UNFLAG. Done by ndmonlib (mon_parity_command, the same code
 * as nd500x's shell and the ndparity program); ADD, STRIP and CHECK take host file names, as
 * this shell's other commands do. ndmonlib docs/parity.md. */
void nd100x_ndmon_parity(int argc, char **argv);

/* SHELL-DUMPS (no argument: the dumps of the user's ended programs) and SHELL-DUMP <name> (the
 * report of one): the shell's own commands, not SINTRAN's. argv[0] is the command word. Done by
 * ndmonlib (mon_dump_command), the same code as nd500x's shell. ndmonlib docs/dump-files.md. */
void nd100x_ndmon_dump(int argc, char **argv);

/* True for a host file name that is a side file NAME.TYPE.xat (or .xat.bad, .xat.tmp), which
 * holds a file's keys such as "ndfs.parity" and is never a file of its own: ndmonlib
 * mon_xat_is_side_file. The shell's listings and name lookups skip it. False without ndmonlib
 * in the build, which knows no side files. */
bool nd100x_ndmon_is_side_file(const char *name);

/* Called by RUN-PROGRAM before each program. The text after the program name on the line
 * (argv[0..argc-1], the words after the name), as the program reads it from device 0 (MON 1B
 * T 0): a space before each word, then CR. Also opens the scratch file as 100B, as SINTRAN III
 * has it at a program's start. Without ndmonlib in the build it does nothing. */
void nd100x_ndmon_set_command_line(int argc, char **argv);

/* The same, from the text as it stands (the rest of a 70B line from the space after the
 * program name, every space kept: nd-lang probe MONPU on lane 2). */
void nd100x_ndmon_set_command_text(const char *text);

/* The loader has loaded a program and starts it at `start`: ndmonlib's record of the running
 * program (mon_program_load, ndmonlib mon_session.h) is filled from it. */
void nd100x_ndmon_program_loaded(const char *path, uint16_t start);
/* MON 323B: forget the reentrant segments put in memory (each program load, the memory cleared). */
void nd100x_ndmon_reentrant_forget(void);

/* A reentrant subsystem started from @ (ndmonlib MON_COMMAND_START_REENTRANT): the pages of segment
 * `segment` entered in page tables 1 and 2 with ndmonlib's mon_nd100_reentrant_enter (RSEGM := the
 * segment), on the CPU the calling thread works with. Called after nd100x_ndmon_program_loaded.
 * 0, or -1 with why[] (without ndmonlib in the build: always -1). */
int nd100x_ndmon_reentrant_enter(unsigned segment, char *why, size_t why_max);

/* The registers X T A D L B (xtadlb[0..5]) the next ND-100 program of the current session starts
 * with: what the program before it on the terminal had at its MON 0 (ndmonlib
 * mon_nd100_start_registers; lane 2, nd-lang docs/measurements/reentrant-subsystem-start-2026-12-09.md
 * section 5). 1 and xtadlb set, or 0 and xtadlb untouched when no program left any (and without
 * ndmonlib in the build). */
int nd100x_ndmon_start_registers(uint16_t xtadlb[6]);

/* A program's output to another terminal than its own (ndmonlib mon_set_terminal_output): the shell has
 * one terminal, no other has a window, and the bytes go nowhere, as on lane 2 at a terminal nobody is
 * connected to (nd-lang probe GTOT). Without it such a call stops by name. */
void nd100x_ndmon_drop_other_terminals(void);

/* A byte typed at the shell's own prompt, 7 bits, as the terminal driver takes it: a capital letter
 * when 52B has set capital letters. Without ndmonlib the byte itself. */
uint8_t nd100x_ndmon_typed_byte(uint8_t byte);

/* A byte the terminal card has just received, for a program's 1B: the capital letter when 52B has
 * set capital letters, with the even parity bit (ndmonlib mon_terminal_in_byte; lane 2, MONOV: an a
 * typed after 52B mode 1 gave 101B, after mode 0 341B). Taken when the byte lands, so a byte typed
 * before 52B stays as typed (lane 2, GTOX). Without ndmonlib the byte itself. */
uint8_t nd100x_ndmon_received_byte(uint8_t byte);

/* The starter ndmonlib calls when a program names another program in 70B (mon_set_start_program):
 * 0 it will start once the caller has ended, 1 no such program, other values: cannot tell. */
typedef int (*Nd100xNdmonStartProgram)(const char *name, const char *args);
void nd100x_ndmon_set_starter(Nd100xNdmonStartProgram fn);

#endif /* ND100X_NDMON_H */
