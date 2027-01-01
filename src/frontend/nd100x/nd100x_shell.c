/*
 * nd100x_shell.c - Interactive shell for listing, loading and running BPUN/PROG files.
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Copyright (c) 2025 Ronny Hansen
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program (in the main directory of the nd100em
 * distribution in the file COPYING); if not, see <http://www.gnu.org/licenses/>.
 */

#include "nd100x_shell.h"
#include "nd100x_ndmon.h"
#include "nd100_run.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>

#include <dirent.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <errno.h>
#include <poll.h>
#include <termios.h>
#include <unistd.h>
#endif

#include "../ndlib/ndlib_types.h"
#include "../ndlib/ndlib_protos.h"
#include "../../machine/machine_types.h"
#include "../../machine/machine_protos.h"
#include "../../cpu/cpu_types.h"
#include "../../cpu/cpu_protos.h"

#ifdef HAVE_READLINE
#include <readline/readline.h>
#include <readline/history.h>
#endif

/* SINTRAN III's prompt: "@" and nothing after it, the command typed right behind it (lane 2:
 * "\r\n@ORM01" in the SINTRAN lane's session log, nd-lang
 * docs/measurements/shell-mode-oracle-2026-12-11.md section 6, probe NINB). */
#define SHELL_PROMPT "@"

/* The radix the shell prints numbers in (ndlib/nd_radix.h forms: 177773B, -5, 0FFFBH). Octal
 * by default, as the ND tools print numbers; --radix and the command RADIX change it. */
static nd_radix g_shell_radix = ND_RADIX_OCTAL;

void nd100x_shell_set_radix(nd_radix r)
{
    g_shell_radix = r;
}

/* The text of a 16-bit word in the shell's radix (unsigned) */
static const char *shell_word(char *buf, size_t cap, uint32_t v)
{
    nd_num_text(buf, cap, v, 16, false, g_shell_radix);
    return buf;
}
#define MAX_CMD_LEN  256
#define MAX_TOKENS   10

typedef struct
{
    const char *name;
    const char *abbrev;
    const char *help;
    int (*handler)(const char *nd100_root, int argc, char **argv);
} ShellCommand;

/* Forward declarations */
static int cmd_help(const char *nd100_root, int argc, char **argv);
static int cmd_exit(const char *nd100_root, int argc, char **argv);
static int cmd_list_files(const char *nd100_root, int argc, char **argv);
static int cmd_run_program(const char *nd100_root, int argc, char **argv);
static int cmd_show_regs(const char *nd100_root, int argc, char **argv);
static int cmd_radix(const char *nd100_root, int argc, char **argv);
static int cmd_set_terminal_type(const char *nd100_root, int argc, char **argv);
static int cmd_get_terminal_type(const char *nd100_root, int argc, char **argv);
static int cmd_shell_dump(const char *nd100_root, int argc, char **argv);
static int cmd_shell_parity(const char *nd100_root, int argc, char **argv);
static int cmd_terminal_types(const char *nd100_root, int argc, char **argv);

// clang-format off
static ShellCommand commands[] = {
    {"HELP",          "HE",   "Show this help message", cmd_help},
    {"LIST-FILES",    "LI-FI", "List BPUN/PROG files", cmd_list_files},
    {"RUN-PROGRAM",   "RU-PR", "Load and run a program", cmd_run_program},
    {"SHOW-REGISTERS","SH-RE", "Display CPU registers", cmd_show_regs},
    {"RADIX",         "RA",   "Show or set the radix numbers are printed in (octal, decimal, hex)", cmd_radix},
    {"SET-TERMINAL-TYPE", "SE-TE-TY", "SET-TERMINAL-TYPE [<term>],<type> - set the type; with no type, list the types of the VTM file", cmd_set_terminal_type},
    {"GET-TERMINAL-TYPE", "GE-TE-TY", "Show the terminal type", cmd_get_terminal_type},
    {"SHELL-DUMPS",   "SH-DUMPS", "SHELL-DUMPS - the dumps of the user's ended programs (nd100x's own command, not SINTRAN)", cmd_shell_dump},
    {"SHELL-DUMP",    "SH-DU", "SHELL-DUMP <name> - the report of a dump (nd100x's own command, not SINTRAN)", cmd_shell_dump},
    {"SHELL-PARITY",  "SH-PA", "SHELL-PARITY ADD|STRIP|CHECK <file>... | COPY-IN <pc-file> <(user)name:type> | COPY-OUT <(user)name:type> <pc-file> - even parity in bit 7 (nd100x's own command, not SINTRAN)", cmd_shell_parity},
    {"SHELL-TERMINAL-TYPES", "SH-TE-TY", "SHELL-TERMINAL-TYPES - the terminal types of the VTM file (nd100x's own command, not SINTRAN)", cmd_terminal_types},
    {"EXIT",          "EX",   "Exit the shell", cmd_exit},
    {NULL, NULL, NULL, NULL}
};
// clang-format on

/* The shell's own commands when SINTRAN III's are ndmonlib's (nd100x_ndmon_command). */
static const char *const own_commands[] = {
    "RUN-PROGRAM", "SHOW-REGISTERS", "RADIX",               "SHELL-DUMPS",
    "SHELL-DUMP",  "SHELL-PARITY",   "SHELL-TERMINAL-TYPES", "EXIT",
};
#define OWN_COMMANDS (sizeof own_commands / sizeof own_commands[0])

/**
 * Check if a command name matches a command (supports abbreviation)
 * Abbreviation rules:
 * - Full name match: exact
 * - Abbreviated match: the abbreviation of the command table, e.g. "LI-FI" for "LIST-FILES"
 * - The first whole words of the name: "LIST" matches "LIST-FILES", "LI" does not
 */
static bool cmd_matches(const char *input, const char *full_name, const char *abbrev)
{
    if (!input || !full_name)
    {
        return false;
    }

    /* Uppercase input for case-insensitive comparison */
    char upper_input[MAX_CMD_LEN];
    int i = 0;
    for (; input[i] && i < MAX_CMD_LEN - 1; i++)
    {
        upper_input[i] = (char)toupper((unsigned char)input[i]);
    }
    upper_input[i] = '\0'; /* input longer than the buffer is cut, not overrun */

    /* Exact match on full name or abbreviation */
    if (strcmp(upper_input, full_name) == 0)
    {
        return true;
    }
    if (abbrev && strcmp(upper_input, abbrev) == 0)
    {
        return true;
    }

    /* Prefix match: "LIST" matches "LIST-FILES" */
    size_t len = strlen(upper_input);
    if (strncmp(upper_input, full_name, len) == 0)
    {
        char next = full_name[len];
        return (next == '\0' || next == '-');
    }

    return false;
}

/**
 * Parse a command line into tokens
 * Returns token count, sets tokens array
 */
static int parse_tokens(char *line, char **tokens, int max_tokens)
{
    int count = 0;
    char *ptr = line;

    while (count < max_tokens && *ptr)
    {
        while (isspace((unsigned char)*ptr))
        {
            ptr++;
        }
        if (!*ptr)
        {
            break;
        }

        tokens[count++] = ptr;
        while (*ptr && !isspace((unsigned char)*ptr))
        {
            ptr++;
        }
        if (*ptr)
        {
            *ptr++ = '\0';
        }
    }

    return count;
}

/**
 * Join a directory and a name into out, collapsing a trailing '/' on dir so we
 * never emit a doubled slash (e.g. "images/BPUN//mac.bpun").
 */
static void join_path(char *out, size_t out_sz, const char *dir, const char *name)
{
    size_t dlen = strlen(dir);
    if (dlen > 0 && dir[dlen - 1] == '/')
    {
        snprintf(out, out_sz, "%s%s", dir, name);
    }
    else
    {
        snprintf(out, out_sz, "%s/%s", dir, name);
    }
}

/**
 * List BPUN/PROG files in the nd100Root directory
 * Supports pattern filtering: *.bpun, *.prog, etc.
 */
static int cmd_list_files(const char *nd100_root, int argc, char **argv)
{

    const char *pattern = (argc > 1) ? argv[1] : "*";
    const char *search_dir = nd100_root ? nd100_root : ".";

    DIR *dir = opendir(search_dir);
    if (!dir)
    {
        fprintf(stderr, "Cannot open directory: %s\n", search_dir);
        return -1;
    }

    printf("Files in %s matching '%s':\n", search_dir, pattern);

    struct dirent *entry;
    int count = 0;
    while ((entry = readdir(dir)) != NULL)
    {
        /* NAME.TYPE.xat (and .xat.bad, .xat.tmp) is a side file, not a file of its own */
        if (nd100x_ndmon_is_side_file(entry->d_name))
        {
            continue;
        }
        /* Match pattern */
        bool match = false;
        if (strcmp(pattern, "*") == 0)
        {
            match = true;
        }
        else if (strstr(pattern, "*"))
        {
            /* Simple glob: check extensions */
            const char *ext = strrchr(pattern, '.');
            if (ext)
            {
                const char *file_ext = strrchr(entry->d_name, '.');
                if (file_ext)
                {
                    match = (strcasecmp(file_ext, ext) == 0);
                }
            }
        }
        else
        {
            match = (strcasecmp(entry->d_name, pattern) == 0);
        }

        if (match)
        {
            /* dirent d_type is not portable (MinGW lacks it) - stat instead
             * to keep only regular files. */
            char full[512];
            struct stat st;
            join_path(full, sizeof(full), search_dir, entry->d_name);
            if (stat(full, &st) != 0 || !S_ISREG(st.st_mode))
            {
                continue;
            }

            printf("  %s\n", entry->d_name);
            count++;
        }
    }
    closedir(dir);

    if (count == 0)
    {
        printf("  (no files found)\n");
    }
    return 0;
}

/**
 * Resolve a user-typed program name to an actual regular file in dir.
 *
 * Matching (case-insensitive, so "run mac" finds "MAC.BPUN"):
 *   rank 0: the directory entry equals the typed name exactly
 *   rank 1: entry base name equals the typed name and entry ends in .bpun
 *   rank 2: entry base name equals the typed name and entry ends in .prog
 * The lowest rank wins. If the typed name already resolves to a readable file
 * (e.g. on a case-insensitive host FS), that is used directly.
 *
 * Returns true and fills out[] with the full path on success; false otherwise.
 */
static bool resolve_program_file(const char *dir, const char *name, char *out, size_t out_sz)
{
    /* 1. Exact path as typed - covers absolute names and case-insensitive FS. */
    char cand[512];
    join_path(cand, sizeof(cand), dir, name);
    struct stat st;
    if (stat(cand, &st) == 0 && S_ISREG(st.st_mode))
    {
        snprintf(out, out_sz, "%s", cand);
        return true;
    }

    /* 2. Scan the directory for a case-insensitive match, optionally supplying
     *    a .bpun / .prog extension the user omitted. */
    DIR *d = opendir(dir);
    if (!d)
    {
        return false;
    }

    char best[256] = "";
    int best_rank = 99;
    struct dirent *e;
    while ((e = readdir(d)) != NULL)
    {
        /* No d_type filter here - it is not portable (MinGW lacks it); the
         * final stat() below rejects non-files. */
        if (nd100x_ndmon_is_side_file(e->d_name))
        {
            continue;  /* a side file NAME.TYPE.xat is never a program */
        }
        int rank = 99;
        if (strcasecmp(e->d_name, name) == 0)
        {
            rank = 0;
        }
        else
        {
            const char *dot = strrchr(e->d_name, '.');
            if (dot)
            {
                size_t base_len = (size_t)(dot - e->d_name);
                if (base_len == strlen(name) && strncasecmp(e->d_name, name, base_len) == 0)
                {
                    if (strcasecmp(dot, ".bpun") == 0)
                    {
                        rank = 1;
                    }
                    else if (strcasecmp(dot, ".prog") == 0)
                    {
                        rank = 2;
                    }
                }
            }
        }
        if (rank < best_rank)
        {
            best_rank = rank;
            snprintf(best, sizeof(best), "%s", e->d_name);
        }
    }
    closedir(d);

    if (best_rank == 99)
    {
        return false;
    }

    join_path(cand, sizeof(cand), dir, best);
    if (stat(cand, &st) != 0 || !S_ISREG(st.st_mode))
    {
        return false;
    }
    snprintf(out, out_sz, "%s", cand);
    return true;
}

/* Bank 2 of a 2-bank :PROG: ND100_RUN_BANK2_PHYS_BASE (src/ndmon/nd100_run.h). */

/**
 * Load and run a BPUN program file
 */
static int run_program_file(const char *search_dir, const char *filename);
static int load_program_path(const char *filepath);

static int cmd_run_program(const char *nd100_root, int argc, char **argv)
{

    if (argc < 2)
    {
        fprintf(stderr, "Usage: RUN-PROGRAM <filename>\n");
        return -1;
    }

    /* The words after the name are the program's command line, read from device 0. */
    nd100x_ndmon_set_command_line(argc - 2, argv + 2);
    return run_program_file(nd100_root ? nd100_root : ".", argv[1]);
}

/* The program a running one started through 70B (shell_start_program), loaded when it ends. */
static char s_root[512] = ".";
static char s_next_name[64];
static char s_next_args[256];
static int s_next_pending;

/* ndmonlib's starter (mon_set_start_program): a name that resolves to a program file as
 * RUN-PROGRAM resolves it is noted and started when the caller has ended (0); a name no file in
 * the directory starts with is no program (1, SINTRAN III: NO SUCH FILE NAME); any other name
 * (it shortens a file name: SINTRAN's abbreviation rule for 70B was not measured) cannot be
 * told (-1, the caller stops by name). */
static int shell_start_program(const char *name, const char *args)
{
    char path[512];
    if (resolve_program_file(s_root, name, path, sizeof path))
    {
        snprintf(s_next_name, sizeof s_next_name, "%s", name);
        snprintf(s_next_args, sizeof s_next_args, "%s", args ? args : "");
        s_next_pending = 1;
        return 0;
    }
    DIR *d = opendir(s_root);
    if (!d)
    {
        return -1;
    }
    const size_t n = strlen(name);
    int starts = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL)
    {
        if (strncasecmp(e->d_name, name, n) == 0)
        {
            starts = 1;
        }
    }
    closedir(d);
    return starts ? -1 : 1;
}

int nd100x_shell_next_pending(void)
{
    return s_next_pending;
}

int nd100x_shell_start_next(void)
{
    if (!s_next_pending)
    {
        return -1;
    }
    s_next_pending = 0;
    nd100x_ndmon_set_command_text(s_next_args);
    return run_program_file(s_root, s_next_name);
}

/* Load a program file and arm the CPU (RUN-PROGRAM, and a program started through 70B). */
static int run_program_file(const char *search_dir, const char *filename)
{
    /* Resolve the typed name to a real file. "run mac" -> "MAC.BPUN". */
    char filepath[512];
    if (!resolve_program_file(search_dir, filename, filepath, sizeof(filepath)))
    {
        fprintf(stderr, "No such program: '%s' in %s\n", filename, search_dir);
        if (!nd100x_ndmon_commands_on()) /* SINTRAN III's LIST-FILES lists a user's files, not search_dir */
        {
            fprintf(stderr, "Use LIST-FILES to see available programs.\n");
        }
        return -1; /* CPU is NOT armed - shell stays at the prompt */
    }
    return load_program_path(filepath);
}

static int load_program_path(const char *filepath)
{
    /* The loader is the run library's (src/ndmon/nd100_run.c, nd100_run_load); its messages
     * come back in why[] and are printed here as before. */
    char why[640];
    if (!nd100_run_can_open(filepath, why, sizeof why))
    {
        fprintf(stderr, "%s\n", why);
        return -1;
    }

    printf("Loading %s...\n", filepath);

    cpu_set_start_held(false); /* the load replaces the program that was held */
    Nd100Loaded ld;
    const Nd100LoadResult lr = nd100_run_load(filepath, true, &ld, why, sizeof why);
    if (lr == ND100_LOAD_FAILED)
    {
        if (ld.no_start)
        {
            char lo[24];
            char hi[24];
            fprintf(stderr,
                    "The :BPUN file gives no start address (empty preamble): loaded %s..%s, "
                    "not running.\n",
                    shell_word(lo, sizeof lo, ld.first_bank2),
                    shell_word(hi, sizeof hi, ld.last_bank2));
        }
        else
        {
            fprintf(stderr, "%s\n", why);
        }
        return -1;
    }

    if (ld.notice[0] != '\0')
    {
        /* A warning SINTRAN III prints with MON 64B while it loads (nd100_run.h) */
        printf("%s\n", ld.notice);
    }

    if (ld.is_prog && ld.two_bank)
    {
        char b2a[24];
        char b2b[24];
        printf("2-bank program: Bank 2 %s..%s on the alternative page table.\n",
               shell_word(b2a, sizeof b2a, ld.first_bank2), shell_word(b2b, sizeof b2b, ld.last_bank2));
    }

    if (lr == ND100_LOAD_HELD)
    {
        /* Non-autostart image: the CPU is held with P = start, like a real ND-100 would sit
         * in OPCOM. Stay at the shell prompt. */
        char act[24];
        char at[24];
        printf("Loaded. Action=%s (non-autostart): P set to %s, CPU held.\n",
               shell_word(act, sizeof act, ld.action), shell_word(at, sizeof at, ld.start));
        printf("Use the debugger to run it, or load an autostart image.\n");
        cpu_set_start_held(true);
        return 0;
    }

    /* Armed: hand control back to the caller (main), which runs the program with the run
     * library (nd100_run_execute) and its own terminal I/O, menu and telnet work between
     * slices. */
    char at[24];
    printf("Starting at %s - handing control to the ND-100...\n\n", shell_word(at, sizeof at, ld.start));
    return SHELL_RESULT_RUN;
}

/**
 * Display CPU registers
 */
static int cmd_show_regs(const char *nd100_root, int argc, char **argv)
{
    (void)nd100_root;
    (void)argc;
    (void)argv;


    printf("CPU Registers:\n");

    if (ND100_CPU->is_set_up)
    {
        static const struct
        {
            const char *name;
            int index;
        } rows[] = {{"A:  ", _A}, {"B:  ", _B}, {"D:  ", _D}, {"X:  ", _X},
                    {"L:  ", _L}, {"T:  ", _T}, {"P:  ", _P}};
        char v[24];
        for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++)
        {
            printf("  %s   %s\n", rows[i].name, shell_word(v, sizeof v, g_reg->reg[gPIL][rows[i].index]));
        }
        printf("  STS:   %s\n", shell_word(v, sizeof v, g_reg->reg_STS));
    }

    return 0;
}

/**
 * RADIX: print the radix numbers are shown in, or switch it (RADIX OCTAL|DECIMAL|HEX)
 */
static int cmd_radix(const char *nd100_root, int argc, char **argv)
{
    (void)nd100_root;
    if (argc >= 2)
    {
        nd_radix r;
        if (nd_radix_from_word(argv[1], &r) != 0)
        {
            printf("Radix is OCTAL, DECIMAL or HEX, not %s\n", argv[1]);
            return -1;
        }
        g_shell_radix = r;
    }
    printf("Radix: %s\n", nd_radix_word(g_shell_radix));
    return 0;
}

/**
 * Show help message
 */
/* SET-TERMINAL-TYPE and GET-TERMINAL-TYPE: the whole line as typed (s_line) goes to ndmonlib, which
 * reads it as SINTRAN III does (nd100x_ndmon.c, ndmonlib's @ prompt layer); words cut at spaces lose
 * whether a comma or a space followed the name (ndmonlib BUGS M101). MON 16B from a program then
 * gives the type set here. */
static char s_line[MAX_CMD_LEN];
static char *ask_line(const char *prompt, bool secret);

static int cmd_set_terminal_type(const char *nd100_root, int argc, char **argv)
{
    (void)nd100_root;
    (void)argc;
    (void)argv;
    nd100x_ndmon_set_terminal_type(s_line, ask_line);
    return 0;
}

static int cmd_get_terminal_type(const char *nd100_root, int argc, char **argv)
{
    (void)nd100_root;
    (void)argc;
    (void)argv;
    nd100x_ndmon_get_terminal_type(s_line, ask_line);
    return 0;
}

/* SHELL-DUMPS and SHELL-DUMP: the shell's own commands, not SINTRAN's (nd100x_ndmon_dump, ndmonlib
 * docs/dump-files.md). */
static int cmd_shell_dump(const char *nd100_root, int argc, char **argv)
{
    (void)nd100_root;
    nd100x_ndmon_dump(argc, argv);
    return 0;
}

/* SHELL-PARITY: the shell's own command, not SINTRAN's (nd100x_ndmon_parity, ndmonlib
 * mon_parity.c, docs/parity.md). */
static int cmd_shell_parity(const char *nd100_root, int argc, char **argv)
{
    (void)nd100_root;
    nd100x_ndmon_parity(argc, argv);
    return 0;
}

static int cmd_terminal_types(const char *nd100_root, int argc, char **argv)
{
    (void)nd100_root;
    (void)argc;
    (void)argv;
    nd100x_ndmon_terminal_types();
    return 0;
}

static int cmd_help(const char *nd100_root, int argc, char **argv)
{
    (void)nd100_root;
    (void)argc;
    (void)argv;

    printf("ND-100 Interactive Shell - Available Commands:\n\n");
    for (int i = 0; commands[i].name; i++)
    {
        printf("  %-15s  %s\n", commands[i].name, commands[i].help);
        printf("      (abbrev: %s)\n", commands[i].abbrev);
    }
    printf("\nNote: Commands are case-insensitive and support abbreviation.\n");
    printf("      File names use host extensions (.bpun, .prog, etc)\n");

    return 0;
}

/**
 * Exit the shell
 */
static int cmd_exit(const char *nd100_root, int argc, char **argv)
{
    (void)nd100_root;
    (void)argc;
    (void)argv;

    printf("Exiting shell.\n");
    return 1; /* Signal to exit the shell loop */
}

static int execute_command(const char *nd100_root, char *line);
static bool stop_asked(void);

/* MODE as SINTRAN III runs it (ndmonlib mon_mode.h, the form of nd500x's shell): each line of the
 * job carried out as if typed at the @ prompt; ndmonlib echoes it. A line that starts a program
 * returns SHELL_RESULT_RUN, and shell_loop goes on with the job when the program has ended. The
 * returns are those of execute_command. */
static int run_job(const char *nd100_root)
{
    char line[MAX_CMD_LEN];
    while (!stop_asked() && nd100x_ndmon_job_next(line, sizeof line))
    {
        const int result = execute_command(nd100_root, line);
        if (result == 1 || result == SHELL_RESULT_RUN)
        {
            return result;
        }
    }
    return 0;
}

/* A line through ndmonlib's command list. The returns are those of execute_command. */
static int execute_ndmon_command(const char *nd100_root, char *line)
{
    Nd100xCommand c;
    switch (nd100x_ndmon_command(line, own_commands, OWN_COMMANDS, ask_line, &c))
    {
    case ND100X_COMMAND_DONE:
        return 0;
    case ND100X_COMMAND_HELP:
        printf("nd100x's own commands:\n");
        for (int i = 0; commands[i].name; i++)
        {
            for (size_t k = 0; k < OWN_COMMANDS; k++)
            {
                if (strcmp(commands[i].name, own_commands[k]) == 0)
                {
                    printf("  %-20s  %s\n", commands[i].name, commands[i].help);
                }
            }
        }
        return 0;
    case ND100X_COMMAND_LOGOUT:
        return 1; /* this shell has no log-in: the session is over */
    case ND100X_COMMAND_MODE:
        return run_job(nd100_root);
    case ND100X_COMMAND_START:
        nd100x_ndmon_set_command_text(c.args);
        return load_program_path(c.path);
    case ND100X_COMMAND_OWN:
        for (int i = 0; commands[i].name; i++)
        {
            if (strcmp(commands[i].name, own_commands[c.own_index]) == 0)
            {
                char *tokens[MAX_TOKENS];
                const int argc = parse_tokens(line, tokens, MAX_TOKENS);
                return commands[i].handler(nd100_root, argc, tokens);
            }
        }
        return -1;
    default:
        return -1;
    }
}

/**
 * Execute a single command
 * Returns: 0 = continue, 1 = exit shell, -1 = error
 */
static int execute_command(const char *nd100_root, char *line)
{
    if (!line)
    {
        return 0;
    }
    /* an empty line goes to ndmonlib's command line too: SINTRAN III ends it with CR LF (lane 2,
     * "@\r\n\r\n@"; ndmonlib 8999875) */
    if (nd100x_ndmon_commands_on())
    {
        return execute_ndmon_command(nd100_root, line);
    }
    if (*line == '\0')
    {
        return 0;
    }

    (void)snprintf(s_line, sizeof s_line, "%s", line); /* the line as typed, before the cut */
    char *tokens[MAX_TOKENS];
    int argc = parse_tokens(line, tokens, MAX_TOKENS);

    if (argc == 0)
    {
        return 0;
    }

    /* The command's name ends at a space or a comma, as at SINTRAN III's @ prompt
     * ("SET-TERMINAL-TYPE,,103") */
    char name[MAX_CMD_LEN];
    (void)snprintf(name, sizeof name, "%s", tokens[0]);
    name[strcspn(name, ",")] = '\0';

    /* Find matching command */
    for (int i = 0; commands[i].name; i++)
    {
        if (cmd_matches(name, commands[i].name, commands[i].abbrev))
        {
            int result = commands[i].handler(nd100_root, argc, tokens);
            return result;
        }
    }

    printf("Unknown command: %s\n", tokens[0]);
    printf("Type 'HELP' for available commands.\n");
    return -1;
}

/* The keys typed while the program before ran and that it did not read (nd100x.c); NULL: none. */
static int (*s_typed_ahead)(void *context);
static void *s_typed_ahead_context;

void nd100x_shell_set_typed_ahead(int (*next)(void *context), void *context)
{
    s_typed_ahead = next;
    s_typed_ahead_context = context;
}

/* The host's stop flag (a signal); NULL: none. */
static const volatile int *s_stop;

void nd100x_shell_set_stop(const volatile int *stop)
{
    s_stop = stop;
}

static bool stop_asked(void)
{
    return s_stop && *s_stop;
}

/* The shell waits for a command line (read_line). Not so at a password question: a command is
 * being carried out then, and the program waits until it is done. */
static bool s_at_prompt;

/* The debugger has started the program RUN-PROGRAM holds at its start ("continue" or a step). */
static bool held_program_started(void)
{
    return s_at_prompt && cpu_start_is_held() && cpu_get_run_mode() == CPU_RUNNING;
}

/* The 7-bit bytes of a typed line as the terminal driver takes them (52B, capital letters). */
static void typed_line(char *line)
{
    for (; *line; line++)
    {
        const uint8_t c = (uint8_t)*line;
        *line = (char)(c < 0200 ? nd100x_ndmon_typed_byte(c) : c);
    }
}

/* Waits until standard input can be read (true), or the host's stop flag is set or the debugger
 * starts the held program (false). Looked at ten times a second: the signal may have come just before the wait, or to another thread. */
static bool wait_for_input(void)
{
#ifndef _WIN32
    struct pollfd pfd = {.fd = STDIN_FILENO, .events = POLLIN};
    while (!stop_asked() && !held_program_started())
    {
        const int got = poll(&pfd, 1, 100);
        if (got > 0 || (got < 0 && errno != EINTR))
        {
            break;
        }
#if defined(HAVE_READLINE) && defined(RL_READLINE_VERSION) && RL_READLINE_VERSION >= 0x0700
        /* readline's own handlers only note a signal; this makes them pass it on */
        rl_check_signals();
#endif
    }
#endif
    return !stop_asked() && !held_program_started();
}

#ifdef HAVE_READLINE
/* readline's next key; EOF at the end of the input and when the wait ends without one. */
static int next_key(FILE *in)
{
    while (wait_for_input())
    {
        unsigned char c;
        const ssize_t got = read(fileno(in), &c, 1);
        if (got == 1)
        {
            return c < 0200 ? nd100x_ndmon_typed_byte(c) : c;
        }
        if (got == 0 || errno != EINTR)
        {
            break;
        }
    }
    return EOF;
}
#endif

/* The start of the next command line, from the keys typed ahead. They stay in the terminal's
 * input buffer when a program ends, and the command processor reads them (SINTRAN III VSX/500 L
 * on nd100x, lane 2, 2026-12-02: PTWOA CR DATCL CR TIME-USED CR typed at once ran all three;
 * a program that read one byte of them left the rest as the command). Stops after the CR, so
 * what follows stays where the program the line starts finds it. True: a whole line. */
static bool take_typed_ahead(char *buf, size_t cap)
{
    size_t n = 0;
    bool whole = false;
    while (s_typed_ahead && n + 1 < cap)
    {
        const int ch = s_typed_ahead(s_typed_ahead_context);
        if (ch < 0)
        {
            break;
        }
        if (ch == '\r' || ch == '\n')
        {
            whole = true;
            break;
        }
        buf[n++] = (char)nd100x_ndmon_typed_byte((uint8_t)ch);
    }
    buf[n] = '\0';
    return whole;
}

#ifdef HAVE_READLINE
/* The unfinished line typed ahead, put on readline's line so it is shown and can be edited. */
static const char *s_line_start;
static int insert_line_start(void)
{
    rl_insert_text(s_line_start);
    rl_startup_hook = NULL;
    return 0;
}
#endif

/**
 * Read a line from input (with or without readline)
 */
static char *read_typed_line(const char *prompt)
{
#ifdef HAVE_READLINE
    static char ahead[MAX_CMD_LEN];
    if (take_typed_ahead(ahead, sizeof ahead))
    {
        /* SINTRAN III echoes the CR that ends a command line as CR LF (lane 2, 2026-12-11:
         * "@LIST-FILES\r\n", "@\r\n\r\n@" for an empty line) */
        printf("%s%s\r\n", prompt, ahead);
        return strdup(ahead);
    }
    if (ahead[0])
    {
        s_line_start = ahead;
        rl_startup_hook = insert_line_start;
    }
    rl_getc_function = next_key;
    char *const line = readline(prompt);
    if (line && (stop_asked() || held_program_started()))
    {
        free(line); /* half typed */
        return NULL;
    }
    return line;
#else
    static char buffer[MAX_CMD_LEN];
    const bool whole = take_typed_ahead(buffer, sizeof buffer);
    const size_t start = strlen(buffer);
    printf("%s%s%s", prompt, buffer, whole ? "\r\n" : "");
    fflush(stdout);
    if (whole)
    {
        return buffer;
    }
    if (!wait_for_input())
    {
        return NULL;
    }
    if (fgets(buffer + start, (int)(sizeof(buffer) - start), stdin))
    {
        size_t len = strlen(buffer);
        if (len > 0 && buffer[len - 1] == '\n')
        {
            buffer[len - 1] = '\0';
        }
        typed_line(buffer);
        return buffer;
    }
    return start > 0 && !stop_asked() ? buffer : NULL;
#endif
}

/**
 * Read a command line. While the shell waits for it, nothing runs the CPU (no machine_run): a
 * program RUN-PROGRAM held (a :BPUN with a non-zero action word) sits at its start, and the
 * debugger is told to have the CPU meanwhile, with the mark the input wait of a monitor call uses
 * (cpu_debugger_wait_begin). Before, a debugger request waited for a grant only machine_run gives,
 * and attach, configurationDone and readMemory failed after 10 s each (tests/test_shell_debugger.py).
 * The line is carried out only when the debugger has let go of the CPU (cpu_debugger_wait_end).
 * NULL also when the debugger has started the held program (held_program_started): a line that was
 * half typed is dropped. On Windows the wait for a key cannot be ended, so the program starts
 * when the next line has been typed.
 */
static char *read_line(const char *prompt)
{
    cpu_debugger_wait_begin();
    s_at_prompt = true;
    char *const line = read_typed_line(prompt);
    cpu_debugger_wait_end(s_stop);
    return line;
}

/* The script file, open while a program it started runs: the next lines are read when the
 * program has ended. */
static FILE *s_script;
static int s_script_line;

/* The answer to a password question, not echoed on a terminal. */
static char *read_secret(const char *prompt)
{
    char line[MAX_CMD_LEN];
    printf("%s", prompt);
    (void)fflush(stdout);
#ifdef _WIN32
    const HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    DWORD was = 0;
    const bool tty = GetConsoleMode(in, &was) != 0;
    if (tty)
    {
        (void)SetConsoleMode(in, was & ~(DWORD)ENABLE_ECHO_INPUT);
    }
#else
    struct termios was;
    const bool tty = tcgetattr(STDIN_FILENO, &was) == 0;
    if (tty)
    {
        struct termios off = was;
        off.c_lflag &= ~(tcflag_t)ECHO;
        (void)tcsetattr(STDIN_FILENO, TCSANOW, &off);
    }
#endif
    fflush(stdout);
    char *const got = wait_for_input() ? fgets(line, sizeof line, stdin) : NULL;
#ifdef _WIN32
    if (tty)
    {
        (void)SetConsoleMode(in, was);
    }
#else
    if (tty)
    {
        (void)tcsetattr(STDIN_FILENO, TCSANOW, &was);
    }
#endif
    printf("\n");
    if (!got)
    {
        return NULL;
    }
    line[strcspn(line, "\r\n")] = '\0';
    typed_line(line);
    char *const answer = strdup(line);
    memset(line, 0, sizeof line);
    return answer;
}

/* The answer to a question of a command (Nd100xNdmonAsk): the next line of the script, or typed. */
static char *ask_line(const char *prompt, bool secret)
{
    if (s_script)
    {
        char line[MAX_CMD_LEN];
        if (!fgets(line, sizeof line, s_script))
        {
            return NULL;
        }
        s_script_line++;
        line[strcspn(line, "\r\n")] = '\0';
        printf("%s%s\n", prompt, secret ? "" : line);
        return strdup(line);
    }
    if (secret)
    {
        return read_secret(prompt);
    }
#ifdef HAVE_READLINE
    return read_line(prompt);
#else
    const char *const line = read_line(prompt);
    return line ? strdup(line) : NULL;
#endif
}

/**
 * Execute commands from a script file (script_path), or the rest of the open one (NULL)
 */
static int execute_script(const char *nd100_root, const char *script_path)
{
    if (script_path)
    {
        s_script = fopen(script_path, "r");
        s_script_line = 0;
        if (!s_script)
        {
            fprintf(stderr, "Cannot open script file: %s\n", script_path);
            return -1;
        }
    }
    FILE *f = s_script;

    char line[MAX_CMD_LEN];
    while (!stop_asked() && fgets(line, sizeof(line), f))
    {
        s_script_line++;

        /* Remove trailing newline */
        size_t len = strlen(line);
        if (len > 0 && line[len - 1] == '\n')
        {
            line[len - 1] = '\0';
        }

        /* Skip empty lines and comments */
        if (!*line || *line == '#')
        {
            continue;
        }

        printf("%s%s\n", SHELL_PROMPT, line);
        int result = execute_command(nd100_root, line);
        if (result == 1)
        {
            break; /* EXIT command */
        }
        if (result == SHELL_RESULT_RUN)
        { /* RUN-PROGRAM armed the CPU; the script goes on when the program has ended */
            return SHELL_RESULT_RUN;
        }
        if (result < 0)
        {
            fprintf(stderr, "Script error at line %d\n", s_script_line);
            fclose(f);
            s_script = NULL;
            return -1;
        }
    }

    fclose(f);
    s_script = NULL;
    return 0;
}

static int shell_loop(const char *nd100_root, const char *script_path);

/**
 * Main shell loop
 */
int nd100x_shell_run(const char *nd100_root, const char *script_path)
{
    printf("\n");
    printf("ND-100 Interactive Shell\n");
    printf("Type 'HELP' for available commands\n");
    printf("\n");

#ifdef HAVE_READLINE
    using_history();
#endif

    snprintf(s_root, sizeof s_root, "%s", nd100_root ? nd100_root : ".");
    nd100x_ndmon_set_starter(shell_start_program);
    nd100x_ndmon_drop_other_terminals();

    if (script_path)
    {
        printf("Loading script: %s\n\n", script_path);
    }
    return shell_loop(nd100_root, script_path);
}

int nd100x_shell_continue(void)
{
    cpu_set_start_held(false); /* the program has run */
    return shell_loop(s_root, NULL);
}

static int shell_loop(const char *nd100_root, const char *script_path)
{
    /* A MODE job that started the last program goes on first: it may have been started by a line
     * of the script */
    if (nd100x_ndmon_job_running())
    {
        const int result = run_job(nd100_root);
        if (result == SHELL_RESULT_RUN)
        {
            return SHELL_RESULT_RUN;
        }
        if (result == 1)
        {
            printf("Shell exited.\n");
            return 0;
        }
    }

    /* Execute script if provided, or go on with the one that started the last program */
    if (script_path || s_script)
    {
        int result = execute_script(nd100_root, script_path);
        if (result == SHELL_RESULT_RUN)
        {
            return SHELL_RESULT_RUN; /* script launched a program */
        }
        if (result < 0)
        {
            fprintf(stderr, "Script execution failed\n");
            return -1;
        }
    }

    /* Main REPL loop */
    while (1)
    {
        char *line = stop_asked() ? NULL : read_line(SHELL_PROMPT);
        const bool started = held_program_started();
        s_at_prompt = false;
        if (started && !stop_asked())
        {
#ifdef HAVE_READLINE
            free(line);
#endif
            printf("\nStarted by the debugger - handing control to the ND-100...\n\n");
            return SHELL_RESULT_RUN;
        }
        if (!line)
        {
            printf("\n");
            break; /* EOF */
        }

#ifdef HAVE_READLINE
        if (*line)
        {
            add_history(line);
        }
#endif

        int result = execute_command(nd100_root, line);
        if (result == 1)
        {
#ifdef HAVE_READLINE
            free(line);
#endif
            break; /* EXIT command */
        }
        if (result == SHELL_RESULT_RUN)
        {
#ifdef HAVE_READLINE
            free(line);
#endif
            return SHELL_RESULT_RUN; /* hand control to the machine run loop */
        }

#ifdef HAVE_READLINE
        free(line);
#endif
    }

    printf("Shell exited.\n");
    return 0;
}
