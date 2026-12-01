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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>

#include <dirent.h>
#include <sys/stat.h>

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
static int cmd_shell_parity(const char *nd100_root, int argc, char **argv);

// clang-format off
static ShellCommand commands[] = {
    {"HELP",          "HE",   "Show this help message", cmd_help},
    {"LIST-FILES",    "LI-FI", "List BPUN/PROG files", cmd_list_files},
    {"RUN-PROGRAM",   "RU-PR", "Load and run a program", cmd_run_program},
    {"SHOW-REGISTERS","SH-RE", "Display CPU registers", cmd_show_regs},
    {"RADIX",         "RA",   "Show or set the radix numbers are printed in (octal, decimal, hex)", cmd_radix},
    {"SET-TERMINAL-TYPE", "SE-TE-TY", "SET-TERMINAL-TYPE [<term>],<type> - set the type; with no type, list the types of the VTM file", cmd_set_terminal_type},
    {"GET-TERMINAL-TYPE", "GE-TE-TY", "Show the terminal type", cmd_get_terminal_type},
    {"SHELL-PARITY",  "SH-PA", "SHELL-PARITY ADD|STRIP|CHECK <file>... | COPY-IN <pc-file> <(user)name:type> | COPY-OUT <(user)name:type> <pc-file> - even parity in bit 7 (nd100x's own command, not SINTRAN)", cmd_shell_parity},
    {"EXIT",          "EX",   "Exit the shell", cmd_exit},
    {NULL, NULL, NULL, NULL}
};
// clang-format on

/**
 * Check if a command name matches a command (supports abbreviation)
 * Abbreviation rules:
 * - Full name match: exact
 * - Abbreviated match: each part separated by '-' must match the prefix
 *   e.g., "LI-FI" matches "LIST-FILES", "LI" matches "LIST-FILES"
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

/* Physical word address of Bank 2 of a 2-bank :PROG in shell mode: the second 64K words,
 * right above Bank 1 (which the loader puts at physical = virtual). */
#define SHELL_BANK2_PHYS_BASE 0x10000u

/**
 * Load and run a BPUN program file
 */
static int run_program_file(const char *search_dir, const char *filename);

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
        fprintf(stderr, "Use LIST-FILES to see available programs.\n");
        return -1; /* CPU is NOT armed - shell stays at the prompt */
    }

    /* Hard pre-check: program_load()/LoadBPUN() print an error but return 0 on
     * a failed fopen (STARTADDR stays 0), so their return value cannot be
     * trusted to gate execution. Verify the file is actually readable here so
     * we never arm the CPU on a file we could not open. */
    FILE *probe = fopen(filepath, "rb");
    if (!probe)
    {
        fprintf(stderr, "Cannot open '%s': %s\n", filepath, strerror(errno));
        return -1;
    }
    fclose(probe);

    /* Each program starts on the CPU as a fresh start leaves it: registers 0, paging off, PCR 0,
     * new empty page tables. Without this a 2-bank :PROG left paging on and its page tables
     * behind (machine_prog_map_two_bank), and the next 1-bank program ran through them.
     * cpu_reset() is the reset nd100x already has (cpu.c); it sets the same state as cpu_init():
     * local memory cleared to 0, the memory banks kept. The program is loaded after it. It also
     * arms the CPU (CPU_RUNNING), so
     * the run mode the shell had is put back: only a successful load below arms the CPU. */
    const CPURunMode mode_before = cpu_get_run_mode();
    cpu_reset();
    cpu_set_run_mode(mode_before);

    printf("Loading %s...\n", filepath);

    /* Determine file type by extension. */
    const char *ext = strrchr(filepath, '.');
    bool is_prog = (ext && strcasecmp(ext, ".prog") == 0);

    if (is_prog)
    {
        /* SINTRAN :PROG loadable image. program_load() writes the Bank 1 image
         * and sets STARTADDR to the real entry; the entry also comes from the
         * header via GetLastPROGHeader(). :PROG has no BPUN-style action field -
         * it always autostarts at its start address. */
        if (machine_program_load(BOOT_PROG, 0, filepath, true, 0, false) < 0)
        {
            fprintf(stderr, "Could not load :PROG '%s' - not running.\n", filepath);
            return -1;
        }

        PROG_Header phdr;
        if (!prog_get_last_header(&phdr))
        {
            fprintf(stderr, "Could not read :PROG header - not running.\n");
            return -1;
        }
        /* Every :PROG gets page tables 1 and 2, as SINTRAN gives a background program
         * (machine_prog_map_two_bank, machine.c, has the sources). Bank 2 of a two-bank
         * file is put in the second 64K words of physical memory; for a one-bank file those
         * 64K words are zero, as SINTRAN III showed a one-bank program through page table 2
         * (measured with PED-ENG-J, see machine.c). */
        if (machine_prog_map_two_bank(filepath, SHELL_BANK2_PHYS_BASE, true) < 0)
        {
            fprintf(stderr, "Could not load Bank 2 of '%s' - not running.\n", filepath);
            return -1;
        }
        if (phdr.twoBank)
        {
            char b2a[24];
            char b2b[24];
            printf("2-bank program: Bank 2 %s..%s on the alternative page table.\n",
                   shell_word(b2a, sizeof b2a, phdr.firstBank2),
                   shell_word(b2b, sizeof b2b, phdr.lastBank2));
        }

        gPC = phdr.startAddress;
        nd100x_ndmon_program_loaded(filepath, phdr.startAddress);
        cpu_set_run_mode(CPU_RUNNING);
        char at[24];
        printf("Starting at %s - handing control to the ND-100...\n\n",
               shell_word(at, sizeof at, phdr.startAddress));
        return SHELL_RESULT_RUN;
    }

    /* Otherwise treat as :BPUN. LoadBPUN() returns only the obsolete
     * bootstrap-loader "boot" address, which is NOT the program entry
     * (e.g. MAC.BPUN has boot=0 but its real entry is start=0164316). The
     * fopen pre-check above guards the file-not-found case; a genuinely corrupt
     * image makes program_load() fail, and the shell stays at its prompt. */
    if (machine_program_load(BOOT_BPUN, 0, filepath, true, 0, false) < 0)
    {
        fprintf(stderr, "Could not load BPUN '%s' - not running.\n", filepath);
        return -1;
    }

    /* Per the :BPUN format: the program entry is the "start" field; the
     * "action" field controls autostart - if action == 0 execution begins at
     * start, otherwise the CPU stays in OPCOM (halted) with P = start. Read the
     * real header (program_load left STARTADDR = boot, which is wrong here). */
    BPUN_Header hdr;
    if (!bpun_get_last_header(&hdr))
    {
        fprintf(stderr, "Could not read BPUN header - not running.\n");
        return -1;
    }

    /* A BPUN with an empty preamble (only NUL bytes before '!') has no start address in it;
     * hdr.start is then 0 by default, not a value from the file. Starting there ran
     * DMAC-1915G through empty memory. Refuse by name instead. */
    if (!hdr.hasStart)
    {
        char lo[24];
        char hi[24];
        fprintf(stderr,
                "BPUN '%s' gives no start address (empty preamble): loaded %s..%s, not "
                "running.\n",
                filepath, shell_word(lo, sizeof lo, hdr.address),
                shell_word(hi, sizeof hi, (uint16_t)(hdr.address + hdr.count - 1u)));
        return -1;
    }

    gPC = hdr.start; /* the real program entry (P register) */
    nd100x_ndmon_program_loaded(filepath, hdr.start);

    if (hdr.action != 0)
    {
        /* Non-autostart image: leave the CPU halted with P = start, like a
         * real ND-100 would sit in OPCOM. Stay at the shell prompt. */
        cpu_set_run_mode(CPU_STOPPED);
        char act[24];
        char at[24];
        printf("Loaded. Action=%s (non-autostart): P set to %s, CPU held.\n",
               shell_word(act, sizeof act, hdr.action), shell_word(at, sizeof at, hdr.start));
        printf("Use the debugger to run it, or load an autostart image.\n");
        return 0;
    }

    /* Autostart (action == 0): enter at start and mark the CPU runnable, then
     * hand control back to the caller (main), which drives the real machine
     * run loop - reusing all terminal I/O, menu and telnet plumbing. */
    cpu_set_run_mode(CPU_RUNNING);
    char at[24];
    printf("Starting at %s - handing control to the ND-100...\n\n", shell_word(at, sizeof at, hdr.start));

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

    if (g_reg)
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
/* SET-TERMINAL-TYPE and GET-TERMINAL-TYPE: done by ndmonlib, the same code as nd500x's shell
 * (nd100x_ndmon.c); MON 16B from a program then gives the type set here. */
static int cmd_set_terminal_type(const char *nd100_root, int argc, char **argv)
{
    (void)nd100_root;
    nd100x_ndmon_set_terminal_type(argc, argv);
    return 0;
}

static int cmd_get_terminal_type(const char *nd100_root, int argc, char **argv)
{
    (void)nd100_root;
    (void)argc;
    (void)argv;
    nd100x_ndmon_get_terminal_type();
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

/**
 * Execute a single command
 * Returns: 0 = continue, 1 = exit shell, -1 = error
 */
static int execute_command(const char *nd100_root, char *line)
{
    if (!line || *line == '\0')
    {
        return 0;
    }

    char *tokens[MAX_TOKENS];
    int argc = parse_tokens(line, tokens, MAX_TOKENS);

    if (argc == 0)
    {
        return 0;
    }

    /* Find matching command */
    for (int i = 0; commands[i].name; i++)
    {
        if (cmd_matches(tokens[0], commands[i].name, commands[i].abbrev))
        {
            int result = commands[i].handler(nd100_root, argc, tokens);
            return result;
        }
    }

    printf("Unknown command: %s\n", tokens[0]);
    printf("Type 'HELP' for available commands.\n");
    return -1;
}

/**
 * Read a line from input (with or without readline)
 */
static char *read_line(void)
{
#ifdef HAVE_READLINE
    return readline(SHELL_PROMPT " ");
#else
    static char buffer[MAX_CMD_LEN];
    printf("%s ", SHELL_PROMPT);
    fflush(stdout);
    if (fgets(buffer, sizeof(buffer), stdin))
    {
        size_t len = strlen(buffer);
        if (len > 0 && buffer[len - 1] == '\n')
        {
            buffer[len - 1] = '\0';
        }
        return buffer;
    }
    return NULL;
#endif
}

/**
 * Execute commands from a script file
 */
static int execute_script(const char *nd100_root, const char *script_path)
{
    FILE *f = fopen(script_path, "r");
    if (!f)
    {
        fprintf(stderr, "Cannot open script file: %s\n", script_path);
        return -1;
    }

    char line[MAX_CMD_LEN];
    int line_num = 0;
    while (fgets(line, sizeof(line), f))
    {
        line_num++;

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

        printf("%s %s\n", SHELL_PROMPT, line);
        int result = execute_command(nd100_root, line);
        if (result == 1)
        {
            break; /* EXIT command */
        }
        if (result == SHELL_RESULT_RUN)
        { /* RUN-PROGRAM armed the CPU */
            fclose(f);
            return SHELL_RESULT_RUN;
        }
        if (result < 0)
        {
            fprintf(stderr, "Script error at line %d\n", line_num);
            fclose(f);
            return -1;
        }
    }

    fclose(f);
    return 0;
}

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

    /* Execute script if provided */
    if (script_path)
    {
        printf("Loading script: %s\n\n", script_path);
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
        char *line = read_line();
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
