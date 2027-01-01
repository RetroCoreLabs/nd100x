/*
 * test_shell.c - Unit tests for the ND-100X interactive shell
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * These tests exercise the REAL shipped shell code, not a re-implementation
 * of its logic. nd100x_shell.c is #included directly so the file-static
 * functions (cmd_matches, parse_tokens, execute_command, cmd_list_files,
 * cmd_exit, ...) are reachable and tested exactly as they ship.
 *
 * The two external symbols the shell references - program_load() and the
 * global gReg register file - are stubbed below so the tests link without
 * pulling in the machine, the CPU core or a disk image.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>

/* ---- Stubs for the shell's external dependencies ------------------------ */
/* nd100x_shell.c pulls in cpu_types.h (declares gReg) and machine_protos.h  */
/* (declares program_load).  We provide the definitions here so the shell    */
/* code under test is the real thing while its collaborators are controlled. */

/* Records of the last program_load() call, so RUN-PROGRAM can be verified. */
static int g_prog_load_calls = 0;
static char g_prog_load_path[512];
static int g_prog_load_return = 0100; /* fake entry point (octal 100) */

/* Pull in the real shell implementation (gives access to the statics). */
#ifdef _WIN32
#include <io.h>
/* Windows has no pipe(); _pipe is its own form of the same call (size of the buffer, mode). */
#define pipe(fds) _pipe((fds), 4096, _O_BINARY)
#endif

#include "../src/frontend/nd100x/nd100x_shell.c"

/* Real register file the shell's SHOW-REGISTERS path dereferences. */
Nd100Cpu g_nd100_cpu;

/* Stub loader: never touches disk; just records the request. */
int machine_program_load(BOOT_TYPE boot_type, int boot_unit, const char *image_file, bool verbose,
                         uint16_t text_start, bool overlay_deposit)
{
    (void)boot_type;
    (void)boot_unit;
    (void)verbose;
    (void)text_start;
    (void)overlay_deposit;
    g_prog_load_calls++;
    if (image_file)
    {
        snprintf(g_prog_load_path, sizeof(g_prog_load_path), "%s", image_file);
    }
    else
    {
        g_prog_load_path[0] = '\0';
    }
    return g_prog_load_return;
}

/* nd100_run_load_rt's mapping: not used by these tests. */
int machine_rt_map_segment(const uint16_t *words, unsigned low, unsigned high, unsigned ring)
{
    (void)words;
    (void)low;
    (void)high;
    (void)ring;
    return -1;
}

/* nd100_run_load_rt's mapping of two segments: not used by these tests. */
int machine_rt_map_two_segments(const uint16_t *words, unsigned low, unsigned high, bool fetch_only1,
                                const uint16_t *words2, unsigned low2, unsigned high2, unsigned npit, unsigned apit,
                                unsigned ring, uint32_t phys_base2)
{
    (void)words;
    (void)low;
    (void)high;
    (void)fetch_only1;
    (void)words2;
    (void)low2;
    (void)high2;
    (void)npit;
    (void)apit;
    (void)ring;
    (void)phys_base2;
    return -1;
}

/* nd100_run_start_at's page-table setting (LOAD-BINARY, GOTO-USER): tested in test_run_end.c. */
void machine_prog_set_start_map(bool bank2)
{
    (void)bank2;
}

/* Records of the last machine_prog_map_two_bank() call (2-bank :PROG). */
static int g_map2_calls = 0;
static uint32_t g_map2_base = 0;
static int g_map2_return = 0;
int machine_prog_map_two_bank(const char *image_file, uint32_t phys_base, bool verbose)
{
    (void)image_file;
    (void)verbose;
    g_map2_calls++;
    g_map2_base = phys_base;
    return g_map2_return;
}

/* SET-/GET-TERMINAL-TYPE go to ndmonlib (nd100x_ndmon.c); recorded here, tested in
 * test_ndmon_shell.c with ndmonlib. */
static int g_set_term_calls = 0;
static char g_set_term_last[MAX_CMD_LEN]; /* holds a whole shell line (s_line) */
void nd100x_ndmon_set_terminal_type(const char *line, Nd100xNdmonAsk ask)
{
    (void)ask;
    g_set_term_calls++;
    snprintf(g_set_term_last, sizeof g_set_term_last, "%s", line);
}
static int g_get_term_calls = 0;
static char g_get_term_last[MAX_CMD_LEN]; /* holds a whole shell line (s_line) */
void nd100x_ndmon_get_terminal_type(const char *line, Nd100xNdmonAsk ask)
{
    (void)ask;
    g_get_term_calls++;
    snprintf(g_get_term_last, sizeof g_get_term_last, "%s", line);
}
/* SHELL-PARITY goes to ndmonlib (nd100x_ndmon.c); recorded here, tested in
 * test_ndmon_shell.c with ndmonlib. */
static int g_parity_calls = 0;
static int g_parity_argc = 0;
static char g_parity_last[64];
/* Without ndmonlib the shell's own commands stay; with it: test_shell_commands.py. */
bool nd100x_ndmon_commands_on(void)
{
    return false;
}
Nd100xCommandResult nd100x_ndmon_command(const char *line, const char *const *own, size_t own_count,
                                         Nd100xNdmonAsk ask, Nd100xCommand *out)
{
    (void)line;
    (void)own;
    (void)own_count;
    (void)ask;
    (void)out;
    return ND100X_COMMAND_REFUSED;
}
void nd100x_ndmon_terminal_types(void)
{
}
void nd100x_ndmon_dump(int argc, char **argv)
{
    (void)argc;
    (void)argv;
}
void nd100x_ndmon_parity(int argc, char **argv)
{
    g_parity_calls++;
    g_parity_argc = argc;
    snprintf(g_parity_last, sizeof g_parity_last, "%s", argc >= 2 ? argv[argc - 1] : "");
}
/* Side files NAME.TYPE.xat are known by ndmonlib (mon_xat_is_side_file, tested there); this
 * stand-in for the test without ndmonlib takes a name with ".xat" in it as one. */
bool nd100x_ndmon_is_side_file(const char *name)
{
    return strstr(name, ".xat") != NULL;
}
/* RUN-PROGRAM hands the words after the name to ndmonlib (nd100x_ndmon.c); recorded here,
 * tested in test_ndmon_shell.c with ndmonlib. */
static int g_cmdline_argc = -1;
void nd100x_ndmon_set_command_line(int argc, char **argv)
{
    (void)argv;
    g_cmdline_argc = argc;
}
void nd100x_ndmon_set_command_text(const char *text)
{
    (void)text;
}
void nd100x_ndmon_set_starter(Nd100xNdmonStartProgram fn)
{
    (void)fn;
}
/* The shell gives each typed byte to ndmonlib (52B, capital letters); recorded here. */
static bool g_capitals = false;
uint8_t nd100x_ndmon_typed_byte(uint8_t byte)
{
    return g_capitals && byte >= 'a' && byte <= 'z' ? (uint8_t)(byte - 040) : byte;
}
bool nd100x_ndmon_job_running(void)
{
    return false;
}
int nd100x_ndmon_job_next(char *line, size_t max)
{
    (void)line;
    (void)max;
    return 0;
}
void nd100x_ndmon_drop_other_terminals(void)
{
}
void nd100x_ndmon_program_loaded(const char *path, uint16_t start)
{
    (void)path;
    (void)start;
}
void nd100x_ndmon_reentrant_forget(void)
{
}
int nd100x_ndmon_reentrant_enter(unsigned segment, char *why, size_t why_max)
{
    snprintf(why, why_max, "segment %o: no ndmonlib in this test", segment);
    return -1;
}
int nd100x_ndmon_start_registers(uint16_t xtadlb[6])
{
    (void)xtadlb;
    return 0;
}

/* The shell's loader is the run library's (src/ndmon/nd100_run.c, linked into this test, so the
 * real loader steps run on the stubs here). Its run half needs the CPU loop and the MON glue,
 * which this test never reaches: stubs that say so if they are. */
void machine_run(int ticks)
{
    (void)ticks;
    fprintf(stderr, "test_shell: machine_run reached\n");
    abort();
}
void cpu_set_mon_handler_ctx(CpuMonHandlerCtx handler, void *context)
{
    (void)handler;
    (void)context;
}
void cpu_debugger_wait_begin(void)
{
}

static bool g_start_held;
void cpu_set_start_held(bool held)
{
    g_start_held = held;
}

bool cpu_start_is_held(void)
{
    return g_start_held;
}

void cpu_debugger_wait_end(const volatile int *stop_flag)
{
    (void)stop_flag;
}

CpuMonHandlerCtx cpu_get_mon_handler_ctx(void **context)
{
    if (context)
    {
        *context = NULL;
    }
    return NULL;
}
void nd100_mon_glue_call(void *context, uint16_t mon_number)
{
    (void)context;
    (void)mon_number;
}
void nd100_mon_glue_input_ended(Nd100MonGlue *glue)
{
    (void)glue;
}

/* STARTADDR is a real global in cpu.c; define it here so the test links. */

/* Controllable BPUN header the shell reads via GetLastBPUNHeader(). */
static BPUN_Header g_fake_bpun;
static bool g_fake_bpun_valid = true;
bool bpun_get_last_header(BPUN_Header *out)
{
    if (!g_fake_bpun_valid || !out)
    {
        return false;
    }
    *out = g_fake_bpun;
    return true;
}

/* Controllable :PROG header the shell reads via GetLastPROGHeader(). */
static PROG_Header g_fake_prog;
static bool g_fake_prog_valid = true;
/* The stop at a privileged instruction (cpu_instr.c); no instruction runs here. */
void cpu_set_privileged_stop(bool on)
{
    (void)on;
}
bool cpu_get_privileged_stop(uint16_t *p, uint16_t *instr)
{
    (void)p;
    (void)instr;
    return false;
}
bool cpu_get_illegal_stop(uint16_t *next_p)
{
    (void)next_p;
    return false;
}
/* Never called here: cpu_get_privileged_stop above never reports a stop. */
void cpu_privileged_stop_restart(void)
{
}

uint16_t cpu_get_memory_fault_stop(uint16_t *p, uint32_t *address)
{
    (void)p;
    (void)address;
    return 0;
}
/* The page status register at a fault: no fault here, so 0 (nd100_run.c reads it for every run). */
uint16_t cpu_get_memory_fault_pgs(void)
{
    return 0;
}
/* The text of a short :PROG; the fake loads never fail that way. */
const char *prog_last_error(void)
{
    return "";
}
bool prog_get_last_header(PROG_Header *out)
{
    if (!g_fake_prog_valid || !out)
    {
        return false;
    }
    *out = g_fake_prog;
    return true;
}

/* Record the run mode the shell arms via set_cpu_run_mode(). */
static CPURunMode g_run_mode = CPU_STOPPED;
void cpu_set_run_mode(CPURunMode new_mode)
{
    g_run_mode = new_mode;
}
CPURunMode cpu_get_run_mode(void)
{
    return g_run_mode;
}

/* nd100_run_execute asks why the CPU stopped (a watchpoint gives its own stop text); no
 * watchpoint is set in these tests. */
CpuStopReason cpu_get_stop_reason(void)
{
    return STOP_REASON_NONE;
}
void cpu_get_last_watch_hit(uint32_t *addr, bool *is_write, uint16_t *pc)
{
    *addr = 0;
    *is_write = false;
    *pc = 0;
}

/* cpu_reset(): counted, and whether it came before the load (RUN-PROGRAM resets the CPU
 * first, then loads). Like the real one it arms the CPU; the shell must put the mode back. */
static int g_cpu_reset_calls = 0;
static int g_loads_at_reset = -1;
void cpu_reset(void)
{
    g_cpu_reset_calls++;
    g_loads_at_reset = g_prog_load_calls;
    g_run_mode = CPU_RUNNING;
}

/* cpu_reset_keep_memory(): the reset nd100_run_load does (registers, paging, page tables; the memory
 * kept, as lane 2 kept it between programs). Counted as the reset, as cpu_reset() is. */
void cpu_reset_keep_memory(void)
{
    g_cpu_reset_calls++;
    g_loads_at_reset = g_prog_load_calls;
    g_run_mode = CPU_RUNNING;
}

/* nd100_run_place's trap-free write (cpu_mms.c): the shell never places words; refused, so a call
 * that reached it here would show. */
int Dbg_WriteVirtualMemoryISpace_PIL(uint32_t virtualAddress, uint16_t value, int8_t pil)
{
    (void)virtualAddress;
    (void)value;
    (void)pil;
    return -1;
}

/* ---- Tiny test harness -------------------------------------------------- */
static int g_checks = 0;
static int g_fails = 0;

// clang-format off
#define CHECK(cond, ...) do {                        \
    g_checks++;                                      \
    if (!(cond)) {                                   \
        g_fails++;                                   \
        printf("  FAIL: ");                          \
        printf(__VA_ARGS__);                         \
        printf("   [%s:%d]\n", __FILE__, __LINE__);  \
    }                                                \
} while (0)
// clang-format on

/* Capture stdout produced by fn() into a buffer, so we can assert on it.
 *
 * The real stdout descriptor is saved with dup() BEFORE any redirection and is
 * ALWAYS restored with dup2() afterwards - on every path, including when the
 * temp file or the dup() itself fails. This guarantees the controlling tty is
 * never left wired to a temp/closed descriptor after this function returns. */
static void capture_stdout(void (*fn)(void *), void *arg, char *out, size_t out_sz)
{
    out[0] = '\0';

    /* Save the real stdout first; if we cannot, run without capturing so we
     * never risk clobbering the tty. */
    fflush(stdout);
    int saved = dup(fileno(stdout));
    if (saved < 0)
    {
        fn(arg);
        return;
    }

    char tmpl[] = "/tmp/nd100x-shell-cap-XXXXXX";
    int tmpfd = mkstemp(tmpl);
    if (tmpfd < 0)
    {
        /* No temp file: run uncaptured, nothing was redirected, tty intact. */
        close(saved);
        fn(arg);
        return;
    }

    /* Redirect. If dup2 fails, restore immediately and bail. */
    if (dup2(tmpfd, fileno(stdout)) < 0)
    {
        dup2(saved, fileno(stdout));
        close(saved);
        close(tmpfd);
        unlink(tmpl);
        fn(arg);
        return;
    }

    fn(arg);

    /* Restore the real stdout - this is the critical tty reset. */
    fflush(stdout);
    dup2(saved, fileno(stdout));
    close(saved);

    lseek(tmpfd, 0, SEEK_SET);
    ssize_t n = read(tmpfd, out, out_sz - 1);
    out[n > 0 ? n : 0] = '\0';
    close(tmpfd);
    unlink(tmpl);
}

/* ======================================================================== */
/* Test: the REAL cmd_matches() abbreviation/prefix logic                    */
/* ======================================================================== */
static void test_cmd_matches(void)
{
    printf("TEST: cmd_matches() (real shell function)\n");

    /* full-name exact, case-insensitive */
    CHECK(cmd_matches("HELP", "HELP", "HE"), "HELP should match HELP");
    CHECK(cmd_matches("help", "HELP", "HE"), "help (lowercase) should match HELP");
    CHECK(cmd_matches("HeLp", "HELP", "HE"), "mixed case should match HELP");

    /* declared abbreviation exact */
    CHECK(cmd_matches("HE", "HELP", "HE"), "HE should match HELP via abbrev");
    CHECK(cmd_matches("LI-FI", "LIST-FILES", "LI-FI"), "LI-FI should match LIST-FILES");
    CHECK(cmd_matches("SH-RE", "SHOW-REGISTERS", "SH-RE"), "SH-RE should match SHOW-REGISTERS");

    /* word-boundary prefix match */
    CHECK(cmd_matches("LIST", "LIST-FILES", "LI-FI"), "LIST should prefix-match LIST-FILES");
    CHECK(cmd_matches("SHOW", "SHOW-REGISTERS", "SH-RE"),
          "SHOW should prefix-match SHOW-REGISTERS");

    /* NEGATIVE cases - must NOT match */
    CHECK(!cmd_matches("HELPX", "HELP", "HE"), "HELPX must NOT match HELP (overlong)");
    CHECK(!cmd_matches("SH", "SHOW-REGISTERS", "SH-RE"),
          "SH must NOT prefix-match SHOW-REGISTERS (not a word boundary: next char 'O')");
    CHECK(!cmd_matches("XYZ", "HELP", "HE"), "XYZ must NOT match HELP");
    CHECK(!cmd_matches("", "HELP", "HE"), "empty string must NOT match HELP");
}

/* ======================================================================== */
/* Test: the REAL parse_tokens() tokenizer                                   */
/* ======================================================================== */
static void test_parse_tokens(void)
{
    printf("TEST: parse_tokens() (real shell function)\n");

    {
        char line[] = "LIST-FILES *.bpun extra";
        char *tok[MAX_TOKENS];
        int n = parse_tokens(line, tok, MAX_TOKENS);
        CHECK(n == 3, "expected 3 tokens, got %d", n);
        CHECK(n >= 1 && strcmp(tok[0], "LIST-FILES") == 0, "tok0 wrong");
        CHECK(n >= 2 && strcmp(tok[1], "*.bpun") == 0, "tok1 wrong");
        CHECK(n >= 3 && strcmp(tok[2], "extra") == 0, "tok2 wrong");
    }
    { /* leading/trailing/multiple spaces and tabs */
        char line[] = "   HELP\t\t  ";
        char *tok[MAX_TOKENS];
        int n = parse_tokens(line, tok, MAX_TOKENS);
        CHECK(n == 1, "whitespace-heavy line: expected 1 token, got %d", n);
        CHECK(n == 1 && strcmp(tok[0], "HELP") == 0, "expected HELP token");
    }
    { /* empty line */
        char line[] = "";
        char *tok[MAX_TOKENS];
        int n = parse_tokens(line, tok, MAX_TOKENS);
        CHECK(n == 0, "empty line: expected 0 tokens, got %d", n);
    }
    { /* max-tokens clamp */
        char line[] = "a b c d e f g h i j k l m n";
        char *tok[MAX_TOKENS];
        int n = parse_tokens(line, tok, MAX_TOKENS);
        CHECK(n == MAX_TOKENS, "expected clamp to %d tokens, got %d", MAX_TOKENS, n);
    }
}

/* ======================================================================== */
/* Test: the REAL execute_command() dispatch + return codes                  */
/* ======================================================================== */
static void run_exec(void *arg)
{
    /* arg is a char* mutable command line */
    int *rc = ((struct {
                  char *line;
                  int *rc;
              } *)arg)
                  ->rc;
    char *line = ((struct {
                     char *line;
                     int *rc;
                 } *)arg)
                     ->line;
    *rc = execute_command(NULL, line);
}

static int exec_line(const char *cmd)
{
    /* execute_command mutates the buffer (tokenizing in place). */
    char buf[MAX_CMD_LEN];
    snprintf(buf, sizeof(buf), "%s", cmd);
    char sink[4096];
    int rc = 0;
    struct
    {
        char *line;
        int *rc;
    } a = {buf, &rc};
    capture_stdout(run_exec, &a, sink, sizeof(sink));
    return rc;
}

static void test_execute_command(void)
{
    printf("TEST: execute_command() (real dispatch)\n");

    CHECK(exec_line("EXIT") == 1, "EXIT must return 1 (exit shell)");
    CHECK(exec_line("EX") == 1, "EX abbrev must return 1");
    CHECK(exec_line("HELP") == 0, "HELP must return 0 (continue)");
    CHECK(exec_line("HE") == 0, "HE abbrev must return 0");
    CHECK(exec_line("") == 0, "empty line must return 0 (no-op)");
    CHECK(exec_line("BOGUS-COMMAND") == -1, "unknown command must return -1");

    /* RUN-PROGRAM with no filename -> usage error (-1), no load attempted */
    g_prog_load_calls = 0;
    CHECK(exec_line("RUN-PROGRAM") == -1, "RUN-PROGRAM with no arg must return -1");
    CHECK(g_prog_load_calls == 0, "no filename -> program_load must NOT be called");
}

/* ======================================================================== */
/* Test: RUN-PROGRAM builds the correct path and calls the loader            */
/* ======================================================================== */
static int g_runprog_rc;
static char g_runprog_root[256];
static char g_runprog_line[MAX_CMD_LEN];
static void run_runprog(void *arg)
{
    (void)arg;
    g_runprog_rc = execute_command(g_runprog_root, g_runprog_line);
}

static void make_file(const char *dir, const char *name)
{
    char p[512];
    snprintf(p, sizeof(p), "%s/%s", dir, name);
    FILE *f = fopen(p, "w");
    if (f)
    {
        fputs("x", f);
        fclose(f);
    }
}

/* RUN-PROGRAM on a :PROG image: always autostarts at hdr.startAddress. */
static void check_run_prog_image(const char *dir, char *sink, size_t sink_size)
{
    /* :PROG image: always autostarts at hdr.startAddress (no action field). */
    make_file(dir, "tool.prog");
    g_prog_load_calls = 0;
    g_fake_prog_valid = true;
    g_fake_prog.startAddress = 0177777;
    g_fake_prog.twoBank = false;
    g_run_mode = CPU_STOPPED;
    g_nd100_cpu.regs.reg[0][_P] = 0;
    snprintf(g_runprog_line, sizeof(g_runprog_line), "RUN-PROGRAM tool.prog");
    capture_stdout(run_runprog, NULL, sink, sink_size);
    CHECK(g_runprog_rc == SHELL_RESULT_RUN, ":PROG image must return SHELL_RESULT_RUN");
    CHECK(g_prog_load_calls == 1, ":PROG must call program_load once, got %d", g_prog_load_calls);
    CHECK(g_run_mode == CPU_RUNNING, ":PROG must arm CPU_RUNNING");
    CHECK(g_nd100_cpu.regs.reg[0][_P] == 0177777, ":PROG must set gPC = hdr.startAddress");
}

/* RUN-PROGRAM on a 2-bank :PROG: Bank 2 is put behind the alternative page table at
 * physical 0x10000 and the program starts; when that fails the CPU is not armed. */
static void check_run_prog_two_bank(const char *dir, char *sink, size_t sink_size)
{
    make_file(dir, "two.prog");
    g_fake_prog_valid = true;
    g_fake_prog.startAddress = 030031;
    g_fake_prog.firstBank2 = 0;
    g_fake_prog.lastBank2 = 026011;
    g_fake_prog.twoBank = true;

    g_map2_calls = 0;
    g_map2_return = 0;
    g_run_mode = CPU_STOPPED;
    snprintf(g_runprog_line, sizeof(g_runprog_line), "RUN-PROGRAM two.prog");
    capture_stdout(run_runprog, NULL, sink, sink_size);
    CHECK(g_runprog_rc == SHELL_RESULT_RUN, "2-bank :PROG must run, got %d", g_runprog_rc);
    CHECK(g_map2_calls == 1, "2-bank :PROG must map Bank 2 once, got %d", g_map2_calls);
    CHECK(g_map2_base == 0x10000u, "Bank 2 base must be 0x10000, got 0x%x", (unsigned)g_map2_base);
    CHECK(g_nd100_cpu.regs.reg[0][_P] == 030031, "2-bank :PROG must set gPC = hdr.startAddress");
    CHECK(strstr(sink, "alternative page table") != NULL, "2-bank :PROG must say so: %s", sink);

    g_map2_calls = 0;
    g_map2_return = -1;
    g_run_mode = CPU_STOPPED;
    capture_stdout(run_runprog, NULL, sink, sink_size);
    CHECK(g_runprog_rc == -1, "failed Bank 2 map must return -1, got %d", g_runprog_rc);
    CHECK(g_run_mode == CPU_STOPPED, "failed Bank 2 map must NOT arm the CPU");

    g_map2_return = 0;
    g_fake_prog.twoBank = false;
    g_map2_calls = 0;
    capture_stdout(run_runprog, NULL, sink, sink_size);
    CHECK(g_map2_calls == 0, "1-bank :PROG must not map Bank 2, got %d", g_map2_calls);
}

/* RUN-PROGRAM resets the CPU (cpu_reset) before every load, so a 1-bank program after a
 * 2-bank one does not run with the paging and page tables the 2-bank one left. A load that
 * fails after the reset leaves the CPU as the shell had it, not armed. */
static void check_run_prog_resets(const char *dir, char *sink, size_t sink_size)
{
    make_file(dir, "one.prog");
    g_fake_prog_valid = true;
    g_fake_prog.startAddress = 01000;
    g_fake_prog.twoBank = false;

    g_cpu_reset_calls = 0;
    g_prog_load_calls = 0;
    g_prog_load_return = 0;
    g_run_mode = CPU_STOPPED;
    snprintf(g_runprog_line, sizeof(g_runprog_line), "RUN-PROGRAM one.prog");
    capture_stdout(run_runprog, NULL, sink, sink_size);
    CHECK(g_cpu_reset_calls == 1, "RUN-PROGRAM must reset the CPU once, got %d", g_cpu_reset_calls);
    CHECK(g_loads_at_reset == 0, "RUN-PROGRAM must reset the CPU before the load");
    CHECK(g_runprog_rc == SHELL_RESULT_RUN && g_run_mode == CPU_RUNNING, "and then run");

    g_cpu_reset_calls = 0;
    g_prog_load_return = -1;
    g_run_mode = CPU_STOPPED;
    snprintf(g_runprog_line, sizeof(g_runprog_line), "RUN-PROGRAM one.prog");
    capture_stdout(run_runprog, NULL, sink, sink_size);
    CHECK(g_cpu_reset_calls == 1, "a failed load still followed the reset");
    CHECK(g_runprog_rc == -1 && g_run_mode == CPU_STOPPED,
          "a failed load after the reset must NOT arm the CPU (the reset arms it; the shell puts the mode back)");
    g_prog_load_return = 0;

    g_cpu_reset_calls = 0;
    snprintf(g_runprog_line, sizeof(g_runprog_line), "RUN-PROGRAM no-such-file");
    capture_stdout(run_runprog, NULL, sink, sink_size);
    CHECK(g_cpu_reset_calls == 0, "a missing file must not reset the CPU");
}

/* RUN-PROGRAM on a missing file: error, loader not called, CPU not armed. */
static void check_run_missing_file(char *sink, size_t sink_size)
{
    /* Missing file: no resolve -> error, loader NOT called, CPU NOT armed. */
    g_prog_load_calls = 0;
    g_run_mode = CPU_STOPPED;
    snprintf(g_runprog_line, sizeof(g_runprog_line), "RUN-PROGRAM does-not-exist");
    capture_stdout(run_runprog, NULL, sink, sink_size);
    CHECK(g_runprog_rc == -1, "missing file must return -1, got %d", g_runprog_rc);
    CHECK(g_prog_load_calls == 0, "missing file: program_load must NOT be called");
    CHECK(g_run_mode == CPU_STOPPED, "missing file must NOT arm the CPU");
}

static void test_terminal_type_commands(void)
{
    printf("TEST: SET-TERMINAL-TYPE / GET-TERMINAL-TYPE reach ndmonlib\n");
    char line[MAX_CMD_LEN];
    /* The whole line goes to ndmonlib, which reads it as SINTRAN III's CSTTY does: SET-TERMINAL-TYPE,,103 and
     * SET-TERMINAL-TYPE ,103 set the own terminal, SET-TERMINAL-TYPE ,,103 sets 0 (lane 2, nd-lang
     * docs/measurements/set-terminal-type-forms-2026-12-09.md). Cut at spaces, the comma forms were lost
     * (ndmonlib BUGS M101). */
    static const char *const forms[] = {"SET-TERMINAL-TYPE ,93", "SET-TERMINAL-TYPE,,103", "SET-TERMINAL-TYPE ,,103",
                                        "set-terminal-type,,53", "SE-TE-TY,,7"};
    for (size_t i = 0; i < sizeof forms / sizeof forms[0]; i++)
    {
        const int before = g_set_term_calls;
        snprintf(line, sizeof line, "%s", forms[i]);
        CHECK(execute_command(".", line) == 0, "%s returns 0", forms[i]);
        CHECK(g_set_term_calls == before + 1 && strcmp(g_set_term_last, forms[i]) == 0,
              "%s: the whole line reaches ndmonlib (got %d calls, '%s')", forms[i], g_set_term_calls - before,
              g_set_term_last);
    }
    snprintf(line, sizeof line, "GET-TERMINAL-TYPE,36");
    CHECK(execute_command(".", line) == 0 && g_get_term_calls == 1 && strcmp(g_get_term_last, "GET-TERMINAL-TYPE,36") == 0,
          "GET-TERMINAL-TYPE,36: the whole line reaches ndmonlib (got '%s')", g_get_term_last);
}

static void test_shell_parity_command(void)
{
    printf("TEST: SHELL-PARITY reaches ndmonlib with its words\n");
    char line[MAX_CMD_LEN];
    snprintf(line, sizeof line, "SHELL-PARITY COPY-IN hello.plnc (TEST)HELLO:SYMB");
    CHECK(execute_command(".", line) == 0, "SHELL-PARITY returns 0");
    CHECK(g_parity_calls == 1 && g_parity_argc == 4 && strcmp(g_parity_last, "(TEST)HELLO:SYMB") == 0,
          "SHELL-PARITY passes its 4 words on (got %d, %d, '%s')", g_parity_calls, g_parity_argc,
          g_parity_last);
}

static void test_run_program_path(void)
{
    printf("TEST: RUN-PROGRAM resolve + pre-check + CPU arming\n");

    char sink[4096];

    /* Real temp dir with real files - resolve_program_file() and the fopen
     * pre-check now require the file to actually exist. Note the UPPERCASE
     * name: "run mac" must resolve to it case-insensitively. */
    char tmpl[] = "/tmp/nd100x-shell-run-XXXXXX";
    char *dir = mkdtemp(tmpl);
    CHECK(dir != NULL, "could not create temp dir");
    if (!dir)
    {
        return;
    }
    make_file(dir, "MAC.BPUN");
    make_file(dir, "hello.bpun");

    /* Success path (action==0 autostart): resolve, load, enter at hdr.boot (the address the
     * preamble's bootstrap jumps to; hdr.start is the bootstrap), arm the CPU, ask the caller
     * to run. */
    g_prog_load_calls = 0;
    g_fake_bpun_valid = true;
    g_fake_bpun.start = 0164316; /* the bootstrap of the preamble */
    g_fake_bpun.hasStart = true; /* the preamble gave it */
    g_fake_bpun.boot = 070;      /* where the program starts (DITAP-1880D) */
    g_fake_bpun.action = 0;      /* autostart */
    g_run_mode = CPU_STOPPED;
    g_nd100_cpu.regs.reg_STS = 0; /* gPIL = 0 */
    g_nd100_cpu.regs.reg[0][_P] = 0;
    snprintf(g_runprog_root, sizeof(g_runprog_root), "%s", dir);
    snprintf(g_runprog_line, sizeof(g_runprog_line), "RUN-PROGRAM hello.bpun");
    capture_stdout(run_runprog, NULL, sink, sizeof(sink));

    CHECK(g_prog_load_calls == 1, "program_load must be called exactly once, got %d",
          g_prog_load_calls);
    CHECK(g_runprog_rc == SHELL_RESULT_RUN,
          "RUN-PROGRAM autostart must return SHELL_RESULT_RUN(%d), got %d", SHELL_RESULT_RUN,
          g_runprog_rc);
    CHECK(g_run_mode == CPU_RUNNING, "RUN-PROGRAM must arm CPU_RUNNING");
    CHECK(g_nd100_cpu.regs.reg[0][_P] == 070,
          "RUN-PROGRAM must set gPC = hdr.boot (0o70), not the bootstrap; got 0o%o",
          g_nd100_cpu.regs.reg[0][_P]);

    /* Case-insensitive resolution + omitted extension: "run mac" -> MAC.BPUN. */
    g_prog_load_calls = 0;
    g_run_mode = CPU_STOPPED;
    snprintf(g_runprog_line, sizeof(g_runprog_line), "RUN-PROGRAM mac");
    capture_stdout(run_runprog, NULL, sink, sizeof(sink));
    CHECK(g_runprog_rc == SHELL_RESULT_RUN, "'run mac' should resolve MAC.BPUN and run");
    {
        char want[512];
        snprintf(want, sizeof(want), "%s/MAC.BPUN", dir);
        CHECK(strcmp(g_prog_load_path, want) == 0, "'run mac' loaded '%s', expected '%s'",
              g_prog_load_path, want);
    }

    /* Non-autostart image (action != 0): must NOT run; CPU held with P=start. */
    g_prog_load_calls = 0;
    g_fake_bpun.boot = 0100;
    g_fake_bpun.action = 1;   /* non-zero -> OPCOM hold */
    g_run_mode = CPU_RUNNING; /* prove it gets set to STOPPED */
    g_nd100_cpu.regs.reg[0][_P] = 0;
    snprintf(g_runprog_line, sizeof(g_runprog_line), "RUN-PROGRAM MAC.BPUN");
    capture_stdout(run_runprog, NULL, sink, sizeof(sink));
    CHECK(g_runprog_rc == 0, "action!=0 must return 0 (stay at prompt), got %d", g_runprog_rc);
    CHECK(g_run_mode == CPU_STOPPED, "action!=0 must hold the CPU (CPU_STOPPED)");
    CHECK(g_nd100_cpu.regs.reg[0][_P] == 0100, "action!=0 must still set P = hdr.boot");
    g_fake_bpun.action = 0; /* restore for later cases */

    /* No start address in the file (empty preamble, as DMAC-1915G:BPUN): must NOT run, and
     * must not set P to the default 0. */
    g_fake_bpun.hasStart = false;
    g_fake_bpun.start = 0;
    g_fake_bpun.address = 064000;
    g_fake_bpun.count = 070000;
    g_run_mode = CPU_STOPPED;
    g_nd100_cpu.regs.reg[0][_P] = 0123;
    snprintf(g_runprog_line, sizeof(g_runprog_line), "RUN-PROGRAM MAC.BPUN");
    capture_stdout(run_runprog, NULL, sink, sizeof(sink));
    CHECK(g_runprog_rc == -1, "no start in the BPUN must refuse (-1), got %d", g_runprog_rc);
    CHECK(g_run_mode == CPU_STOPPED, "no start in the BPUN must not arm the CPU");
    CHECK(g_nd100_cpu.regs.reg[0][_P] == 0123, "no start in the BPUN must leave P alone");
    g_fake_bpun.hasStart = true; /* restore for later cases */

    check_run_prog_image(dir, sink, sizeof(sink));
    check_run_prog_two_bank(dir, sink, sizeof(sink));
    check_run_prog_resets(dir, sink, sizeof(sink));
    check_run_missing_file(sink, sizeof(sink));

    /* Cleanup */
    char p[512];
    snprintf(p, sizeof(p), "%s/MAC.BPUN", dir);
    unlink(p);
    snprintf(p, sizeof(p), "%s/hello.bpun", dir);
    unlink(p);
    snprintf(p, sizeof(p), "%s/tool.prog", dir);
    unlink(p);
    snprintf(p, sizeof(p), "%s/two.prog", dir);
    unlink(p);
    snprintf(p, sizeof(p), "%s/one.prog", dir);
    unlink(p);
    rmdir(dir);
}

/* ======================================================================== */
/* Test: the REAL cmd_list_files() against a real temp directory             */
/* ======================================================================== */
static char g_list_dir[256];
static char g_list_pattern[64];

static void run_list(void *arg)
{
    (void)arg;
    char *argv[2] = {(char *)"LIST-FILES", g_list_pattern};
    cmd_list_files(g_list_dir, 2, argv);
}

static void test_list_files(void)
{
    printf("TEST: cmd_list_files() (real dir scan + glob)\n");

    char tmpl[] = "/tmp/nd100x-shell-dir-XXXXXX";
    char *dir = mkdtemp(tmpl);
    CHECK(dir != NULL, "could not create temp dir");
    if (!dir)
    {
        return;
    }
    snprintf(g_list_dir, sizeof(g_list_dir), "%s", dir);

    /* Create a mix of files. */
    const char *names[] = {"alpha.bpun", "beta.bpun", "gamma.prog", "readme.txt"};
    for (int i = 0; i < 4; i++)
    {
        char p[512];
        snprintf(p, sizeof(p), "%s/%s", dir, names[i]);
        FILE *f = fopen(p, "w");
        CHECK(f != NULL, "could not create %s", names[i]);
        if (f)
        {
            fputs("x", f);
            fclose(f);
        }
    }

    char out[8192];

    /* Pattern *.bpun -> exactly the two .bpun files, no .prog/.txt */
    snprintf(g_list_pattern, sizeof(g_list_pattern), "*.bpun");
    capture_stdout(run_list, NULL, out, sizeof(out));
    CHECK(strstr(out, "alpha.bpun") != NULL, "*.bpun should list alpha.bpun\n--- output ---\n%s",
          out);
    CHECK(strstr(out, "beta.bpun") != NULL, "*.bpun should list beta.bpun");
    CHECK(strstr(out, "gamma.prog") == NULL, "*.bpun must NOT list gamma.prog");
    CHECK(strstr(out, "readme.txt") == NULL, "*.bpun must NOT list readme.txt");

    /* Pattern * -> everything (4 files) */
    snprintf(g_list_pattern, sizeof(g_list_pattern), "*");
    capture_stdout(run_list, NULL, out, sizeof(out));
    CHECK(strstr(out, "alpha.bpun") && strstr(out, "gamma.prog") && strstr(out, "readme.txt"),
          "'*' should list all files\n--- output ---\n%s", out);

    /* Exact filename match */
    snprintf(g_list_pattern, sizeof(g_list_pattern), "gamma.prog");
    capture_stdout(run_list, NULL, out, sizeof(out));
    CHECK(strstr(out, "gamma.prog") != NULL, "exact match should find gamma.prog");
    CHECK(strstr(out, "alpha.bpun") == NULL, "exact match must not find alpha.bpun");

    /* Cleanup */
    for (int i = 0; i < 4; i++)
    {
        char p[512];
        snprintf(p, sizeof(p), "%s/%s", dir, names[i]);
        unlink(p);
    }
    rmdir(dir);
}

/* ======================================================================== */
/* Test: cmd_exit prints the exit line and signals termination               */
/* ======================================================================== */
static void run_exit(void *arg)
{
    (void)arg;
    int *rc = (int *)arg;
    char *argv[1] = {(char *)"EXIT"};
    *rc = cmd_exit(NULL, 1, argv);
}

static void test_exit(void)
{
    printf("TEST: cmd_exit() return value + message\n");
    char out[1024];
    int rc = 0;
    capture_stdout(run_exit, &rc, out, sizeof(out));
    CHECK(rc == 1, "cmd_exit must return 1, got %d", rc);
    CHECK(strstr(out, "Exiting shell") != NULL, "cmd_exit should print an exit message");
}

/* ======================================================================== */
/* ======================================================================== */
/* Test: RADIX and SHOW-REGISTERS print numbers in the radix (ndlib/nd_radix.h) */
/* ======================================================================== */
static int exec_out(const char *cmd, char *sink, size_t sink_size)
{
    char buf[MAX_CMD_LEN];
    snprintf(buf, sizeof(buf), "%s", cmd);
    int rc = 0;
    struct
    {
        char *line;
        int *rc;
    } a = {buf, &rc};
    capture_stdout(run_exec, &a, sink, sink_size);
    return rc;
}

static void test_radix(void)
{
    printf("TEST: RADIX and SHOW-REGISTERS in octal, decimal and hex\n");
    char out[4096];
    g_nd100_cpu.is_set_up = true;
    g_nd100_cpu.regs.reg[gPIL][_A] = 0177773; /* -5 as a word */
    g_nd100_cpu.regs.reg[gPIL][_P] = 0164316;
    g_nd100_cpu.regs.reg_STS = 0;

    CHECK(exec_out("RADIX", out, sizeof out) == 0 && strstr(out, "Radix: octal") != NULL,
          "RADIX alone reports the default, octal; got: %s", out);
    CHECK(exec_out("SHOW-REGISTERS", out, sizeof out) == 0, "SHOW-REGISTERS returns 0");
    CHECK(strstr(out, "  A:     177773B\n") != NULL, "A in octal, 6 digits and B; got: %s", out);
    CHECK(strstr(out, "  P:     164316B\n") != NULL, "P in octal");
    CHECK(strstr(out, "  STS:   000000B\n") != NULL, "STS in octal with leading zeros");

    CHECK(exec_out("RA DECIMAL", out, sizeof out) == 0 && strstr(out, "Radix: decimal") != NULL,
          "RA DECIMAL switches; got: %s", out);
    exec_out("SH-RE", out, sizeof out);
    CHECK(strstr(out, "  A:     65531\n") != NULL, "A in decimal (a register is unsigned); got: %s", out);

    CHECK(exec_out("radix hex", out, sizeof out) == 0, "radix hex (any case)");
    exec_out("SH-RE", out, sizeof out);
    CHECK(strstr(out, "  A:     0FFFBH\n") != NULL, "A in hex, 0 before a letter, H; got: %s", out);
    CHECK(strstr(out, "  P:     0E8CEH\n") != NULL, "P in hex");

    CHECK(exec_out("RADIX ROMAN", out, sizeof out) == -1 && strstr(out, "not ROMAN") != NULL,
          "a word other than octal/decimal/hex is an error; got: %s", out);
    exec_out("SH-RE", out, sizeof out);
    CHECK(strstr(out, "0FFFBH") != NULL, "a bad word leaves the radix as it was");

    nd100x_shell_set_radix(ND_RADIX_OCTAL); /* as --radix=octal */
    exec_out("SH-RE", out, sizeof out);
    CHECK(strstr(out, "  A:     177773B\n") != NULL, "nd100x_shell_set_radix (--radix) switches back");

    /* nd_num_text knows 1 to 32 bits only; any other width is shown as a fault, not a number. */
    char num[64];
    nd_num_text(num, sizeof num, 5u, 0, false, ND_RADIX_OCTAL);
    CHECK(strcmp(num, "<bad width 0>") == 0, "0 bits is a fault; got: %s", num);
    nd_num_text(num, sizeof num, 5u, 33, false, ND_RADIX_HEX);
    CHECK(strcmp(num, "<bad width 33>") == 0, "33 bits is a fault; got: %s", num);
    nd_num_text(num, sizeof num, 0xFFFFFFFFu, 32, false, ND_RADIX_OCTAL);
    CHECK(strcmp(num, "37777777777B") == 0, "32 bits in octal, 11 digits; got: %s", num);
    nd_num_text(num, sizeof num, 0xFFFFFFFFu, 32, false, ND_RADIX_HEX);
    CHECK(strcmp(num, "0FFFFFFFFH") == 0, "32 bits in hex, 8 digits; got: %s", num);
}

static const char *s_ahead_text;
static int ahead_next(void *context)
{
    (void)context;
    return *s_ahead_text ? (unsigned char)*s_ahead_text++ : -1;
}

/* Capital letters (52B) at the prompt: a line typed ahead, a line read, a secret answer. */
static void test_capital_letters(void)
{
    printf("TEST: capital letters (52B) at the prompt\n");
    int fds[2];
    CHECK(pipe(fds) == 0, "pipe");
    const int keep = dup(STDIN_FILENO);
    (void)dup2(fds[0], STDIN_FILENO);
    setvbuf(stdin, NULL, _IONBF, 0);
    char buf[MAX_CMD_LEN];
    g_capitals = true;
    s_ahead_text = "ab1\r";
    nd100x_shell_set_typed_ahead(ahead_next, NULL);
    CHECK(take_typed_ahead(buf, sizeof buf) && strcmp(buf, "AB1") == 0, "typed ahead; got %s", buf);
    s_ahead_text = "";
    CHECK(write(fds[1], "list zq\nsecret\nlow\n", 19) == 19, "write");
    char *line = read_line("");
    CHECK(line && strcmp(line, "LIST ZQ") == 0, "a line read; got %s", line ? line : "(none)");
    char *secret = read_secret("");
    CHECK(secret && strcmp(secret, "SECRET") == 0, "a secret answer; got %s", secret ? secret : "(none)");
    free(secret);
    g_capitals = false;
    line = read_line("");
    CHECK(line && strcmp(line, "low") == 0, "off: as typed; got %s", line ? line : "(none)");
    nd100x_shell_set_typed_ahead(NULL, NULL);
    (void)dup2(keep, STDIN_FILENO);
    close(keep);
    close(fds[0]);
    close(fds[1]);
}

int main(void)
{
    printf("\n========================================\n");
    printf("ND-100X Shell Unit Tests (real code)\n");
    printf("========================================\n\n");

    test_cmd_matches();
    test_parse_tokens();
    test_execute_command();
    test_terminal_type_commands();
    test_shell_parity_command();
    test_run_program_path();
    test_list_files();
    test_exit();
    test_radix();
    test_capital_letters();

    printf("\n========================================\n");
    printf("Checks: %d   Failures: %d\n", g_checks, g_fails);
    printf("Result: %s\n", g_fails == 0 ? "PASS" : "FAIL");
    printf("========================================\n\n");

    return g_fails == 0 ? 0 : 1;
}
