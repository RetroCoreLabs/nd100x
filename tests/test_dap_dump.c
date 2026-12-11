/*
 * test_dap_dump.c - a debugger on the dump of an ended program (nd100_dump_load.h): what it is
 * told is what it is told of the same program where it stopped.
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * Usage: test_dap_dump            the tests
 *        test_dap_dump make FILE  a dump, for dump_dap.py
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <dap_server.h>
#include <dap_server_cmds.h>

#include <ndmon/mon_config.h>

#include "debugger.h"
#include "cpu_protos.h"
#include "nd100_dump_load.h"
#include "nd100_run.h"
#include "machine_types.h"
#include "machine_protos.h"

static int g_fails;

static void check(int ok, const char *what)
{
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
    {
        g_fails++;
    }
}

/* ---- The program: LDX *+3, LDA ,X, MON 0B, the address, whose page it does not have ---- */

static const uint16_t words[] = {0054003, 0046000, 0153000, 0150000};

static char g_root[] = "/tmp/nd100x-dapdump-XXXXXX";
static char g_path[200];
static char g_file[400];

static void put_be16(FILE *f, uint16_t v)
{
    fputc(v >> 8u, f);
    fputc(v & 0xFF, f);
}

static int make_bpun(void)
{
    static const char pre[] = "\r\n001000/146101\r\n134021\r\n000001";
    uint16_t sum = 0;
    FILE *const f = fopen(g_path, "wb");
    if (!f)
    {
        return 0;
    }
    fwrite(pre, 1, sizeof pre - 1, f);
    fputc('!', f);
    put_be16(f, 01000);
    put_be16(f, 4);
    for (int i = 0; i < 4; i++)
    {
        put_be16(f, words[i]);
        sum = (uint16_t)(sum + words[i]);
    }
    put_be16(f, sum);
    put_be16(f, 0); /* action 0: start at once */
    return fclose(f) == 0;
}

static size_t read_whole(const char *path, uint8_t *b, size_t max)
{
    FILE *const f = fopen(path, "rb");
    const size_t n = f ? fread(b, 1, max, f) : 0;
    if (f)
    {
        (void)fclose(f);
    }
    return n;
}

static int write_file(const char *path, const void *p, size_t n)
{
    FILE *const f = fopen(path, "wb");
    const int ok = f && fwrite(p, 1, n, f) == n;
    if (f)
    {
        (void)fclose(f);
    }
    return ok;
}

/* ---- What a client is told ----------------------------------------------------------------- */

static DAPServer *g_srv;

static int request(DAPCommandType command)
{
    g_srv->current_command.type = command;
    return g_srv->command_callbacks[command](g_srv);
}

static void attach_as(int number)
{
    g_srv->debugger_state.program_context = number;
    check(request(DAP_CMD_ATTACH) == 0, "attach");
}

typedef struct Told
{
    char registers[60000];
    char code[2000];
    char memory[4000];
} Told;

static void add(char *to, size_t size, const char *a, const char *b)
{
    const size_t at = strlen(to);
    (void)snprintf(to + at, size - at, "%s=%s;", a ? a : "", b ? b : "");
}

static void read_at(Told *t, uint32_t address, int count, DAPDataBreakpointAddressSpace space)
{
    ReadMemoryCommandContext *const c = &g_srv->current_command.context.read_memory;
    char n[64];
    memset(c, 0, sizeof *c);
    c->memory_reference = address;
    c->count = (size_t)count;
    c->address_space = space;
    const int r = request(DAP_CMD_READ_MEMORY);
    (void)snprintf(n, sizeof n, "%u:%06o %d -%u", (unsigned)space, (unsigned)address, r,
                   (unsigned)c->unreadable_bytes);
    add(t->memory, sizeof t->memory, n, c->base64_data);
    free((void *)c->base64_data);
}

static void ask(Told *t)
{
    /* the register scopes: the level that runs, all levels, internal read and write, flags, the
     * paging system, a page table; and the registers of every level */
    static const int scopes[] = {1001, 1002, 1010, 1011, 1100, 1200, 1201};
    memset(t, 0, sizeof *t);
    for (size_t i = 0; i < sizeof scopes / sizeof scopes[0] + 16u; i++)
    {
        VariablesCommandContext *const v = &g_srv->current_command.context.variables;
        memset(v, 0, sizeof *v);
        v->variables_reference =
            i < sizeof scopes / sizeof scopes[0] ? scopes[i] : 1300 + (int)(i - sizeof scopes / sizeof scopes[0]);
        (void)request(DAP_CMD_VARIABLES);
        for (int k = 0; k < v->variable_count; k++)
        {
            add(t->registers, sizeof t->registers, v->variable_array[k].name, v->variable_array[k].value);
            free((void *)v->variable_array[k].name);
            free((void *)v->variable_array[k].value);
            free((void *)v->variable_array[k].type);
        }
        free(v->variable_array);
    }
    DisassembleCommandContext *const d = &g_srv->current_command.context.disassemble;
    memset(d, 0, sizeof *d);
    d->memory_reference = 01000u;
    d->instruction_count = 3;
    (void)request(DAP_CMD_DISASSEMBLE);
    for (int k = 0; k < d->actual_instruction_count; k++)
    {
        add(t->code, sizeof t->code, d->instructions[k].address, d->instructions[k].instruction);
        free((void *)d->instructions[k].address);
        free((void *)d->instructions[k].instruction);
    }
    free(d->instructions);
    read_at(t, 01000u, 8, DAP_DATA_BP_ADDR_VIRTUAL);
    read_at(t, 01000u, 8, DAP_DATA_BP_ADDR_PHYSICAL);
    read_at(t, 01774u, 16, DAP_DATA_BP_ADDR_VIRTUAL); /* over a page end */
    read_at(t, 0150000u, 4, DAP_DATA_BP_ADDR_VIRTUAL);
}

static void same(const char *live, const char *dump, const char *what)
{
    check(live[0] && strcmp(live, dump) == 0, what);
    if (strcmp(live, dump) != 0)
    {
        printf("  where it stopped: %s\n  the dump:         %s\n", live, dump);
    }
}

/* ---- The dump ------------------------------------------------------------------------------ */

static int start_machine(int mms)
{
    Nd100MachineSettings s;
    char why[256];
    nd100_run_machine_defaults(&s);
    s.mms_type = mms;
    if (nd100_run_machine_start(&s, why, sizeof why) != 0)
    {
        printf("  %s\n", why);
        return 0;
    }
    return 1;
}

/* Runs the program to its fault, which writes the dump; that is moved to g_file. live: what a debugger on
 * the program is told. */
static int fault_and_dump(Told *live)
{
    char why[512];
    char made[400];
    Nd100Loaded loaded;
    Nd100RunRequest req;
    Nd100RunResult res;
    memset(&req, 0, sizeof req);
    if (nd100_run_load(g_path, false, &loaded, why, sizeof why) != ND100_LOAD_ARMED)
    {
        printf("  %s\n", why);
        return 0;
    }
    if (machine_prog_map_two_bank(NULL, 0x10000u, false) != 0)
    {
        return 0;
    }
    mms_update_page_table_entry(1, 064, Four, 0);
    check(nd100_run_execute(&req, &res) == ND100_RUN_FAULT &&
              strstr(res.text, "page fault at P=001001B, address 150000B") != NULL,
          "the program faults");
    (void)snprintf(made, sizeof made, "%s-DUMPS/SYSTEM/%.*s.DUMP", g_root, (int)strcspn(res.dump.name, ":"),
                   res.dump.name);
    static uint8_t b[4u << 20];
    const size_t n = read_whole(made, b, sizeof b);
    if (n == 0 || !write_file(g_file, b, n))
    {
        printf("  no dump: %s%s\n", made, res.dump.why);
        return 0;
    }
    if (live)
    {
        /* P of the dump is the instruction that failed; the CPU stands where the fault left it */
        const uint16_t pc = gPC;
        gPC = 01001;
        check(debugger_add_program(cpu_bound(), 1, "MEMFLT") == 0, "the live program is known");
        attach_as(1);
        ask(live);
        debugger_remove_program(cpu_bound(), 1);
        gPC = pc;
    }
    return 1;
}

static void refused_bytes(const char *what, size_t at, const char *change, size_t n, size_t shorter,
                          const char *want)
{
    static uint8_t b[4u << 20];
    char why[400] = "";
    char path[400];
    char line[600];
    Nd100LoadedDump d;
    const size_t size = read_whole(g_file, b, sizeof b);
    (void)snprintf(path, sizeof path, "%s/CHANGED.DUMP", g_root);
    memcpy(&b[at], change, n);
    (void)write_file(path, b, size - shorter);
    const int r = nd100_dump_load(path, &d, why, sizeof why);
    (void)snprintf(line, sizeof line, "%s is refused: %s", what, why);
    check(r != 0 && strstr(why, want) != NULL, line);
    if (r == 0)
    {
        nd100_dump_unload(&d);
    }
}

/* Where the version of the MAP block stands in the file. */
static size_t version_of_map(void)
{
    static uint8_t b[4u << 20];
    const size_t n = read_whole(g_file, b, sizeof b);
    size_t at = 0;
    for (size_t i = 0; i + 6u < n; i++)
    {
        if (memcmp(&b[i], "MAP \0\2", 6) == 0)
        {
            at = i + 4u;
        }
    }
    return at;
}

static void tests_with(int mms)
{
    static Told live;
    static Told dump;
    static Nd100LoadedDump d;
    char why[400] = "";
    printf("--- MMS %d\n", mms);
    check(fault_and_dump(&live), "the dump is written");
    const uint16_t pcr = g_reg->reg_PCR[gPIL];
    const bool sixteen = g_mms_type == MMS2 && (pcr & 4u) != 0;
    printf("  PCR %06o, %s page tables\n", (unsigned)pcr, sixteen ? "16" : "4");
    nd100_run_machine_stop();
    /* a machine of the other paging system: the dump says which one it is of */
    check(start_machine(mms == 2 ? 1 : 2) && nd100_dump_load(g_file, &d, why, sizeof why) == 0,
          "it is read into a fresh machine");
    if (why[0])
    {
        printf("  %s\n", why);
        return;
    }
    check(strstr(d.program, "MEMFLT") != NULL && strstr(d.text, "page fault at P=001001B") != NULL &&
              STS_PAGING_ON_IS_SET && (g_mms_type == MMS2) == (mms == 2) && cpu_get_run_mode() == CPU_PAUSED,
          "its name, its stop, paging on and the paging system as it was");
    printf("  %s: %s  paging %d, MMS %d, run mode %d\n", d.program, d.text, STS_PAGING_ON_IS_SET ? 1 : 0,
           g_mms_type == MMS2 ? 2 : 1, (int)cpu_get_run_mode());
    check(debugger_add_dump(d.cpu, 2, d.program, d.text) == 0, "the dump is known");
    attach_as(2);
    ask(&dump);
    same(live.registers, dump.registers, "the registers are those of the stop");
    same(live.code, dump.code, "the disassembly is");
    same(live.memory, dump.memory, "the memory is, and what has no page has none");
    StackTraceCommandContext *const s = &g_srv->current_command.context.stack_trace;
    memset(s, 0, sizeof *s);
    check(request(DAP_CMD_STACK_TRACE) == 0 && s->frame_count == 1 && s->frames[0].instruction_pointer_reference == 01001,
          "the stack: the instruction that failed");
    for (int k = 0; k < s->frame_count; k++)
    {
        free((void *)s->frames[k].name);
        free((void *)s->frames[k].source_path);
        free((void *)s->frames[k].source_name);
    }
    free(s->frames);

    /* A page the tables name and the dump does not hold is not shown as zeros. */
    d.here[0] &= (uint8_t)~1u;
    Told t;
    memset(&t, 0, sizeof t);
    read_at(&t, 01000u, 4, DAP_DATA_BP_ADDR_VIRTUAL);
    read_at(&t, 01000u, 4, DAP_DATA_BP_ADDR_PHYSICAL);
    check(Dbg_ReadPhysicalMemory(01000u) == -1 && strstr(t.memory, " -4=") != NULL &&
              strstr(strchr(t.memory, ';') + 1, " -4=") != NULL,
          "a page that is not in the dump cannot be read");
    printf("  %s\n", t.memory);
    debugger_remove_program(d.cpu, 0);
    nd100_dump_unload(&d);

    refused_bytes("a dump of an ND-500 program", 9, "500", 3, 0, "kind 500");
    refused_bytes("a dump that is cut off", 0, "", 0, 40, "cut off");
    refused_bytes("a file that is no dump", 0, "X", 1, 0, "");
    refused_bytes("a dump whose MAP block is the older form", version_of_map(), "\0\1", 2, 0, "version 1");
}

int main(int argc, char **argv)
{
    char path[400];
    if (!mkdtemp(g_root) || chdir(g_root) != 0) /* mon_init opens its scratch file in the working folder */
    {
        perror(g_root);
        return 1;
    }
    (void)snprintf(path, sizeof path, "%s/USERS.JSON", g_root);
    static const char users[] =
        "{\"users\": [{\"name\": \"SYSTEM\", \"directory_index\": 0, \"user_index\": 1}]}";
    (void)write_file(path, users, sizeof users - 1u);
    (void)snprintf(g_file, sizeof g_file, "%s/MEMFLT.DUMP", g_root);
    (void)snprintf(g_path, sizeof g_path, "%s/MEMFLT.BPUN", g_root);
    if (!make_bpun() || !start_machine(2))
    {
        return 1;
    }
    nd100x_ndmon_enable(NULL, NULL, g_root, "SYSTEM");

    DAPServerConfig config;
    memset(&config, 0, sizeof config);
    config.transport.type = DAP_TRANSPORT_TCP;
    config.transport.config.tcp.host = "localhost";
    g_srv = dap_server_create(&config);
    if (!g_srv || debugger_bind_server(g_srv) != 0)
    {
        return 1;
    }
    if (argc == 3 && strcmp(argv[1], "make") == 0)
    {
        (void)snprintf(g_file, sizeof g_file, "%s", argv[2]);
        check(fault_and_dump(NULL), "the dump is written");
    }
    else
    {
        tests_with(2);
        nd100_run_machine_stop();
        if (start_machine(1))
        {
            tests_with(1);
        }
    }
    dap_server_free(g_srv);
    nd100_run_machine_stop();
    /* the root and the dump folder beside it (ndmonlib docs/dump-files.md) */
    (void)snprintf(path, sizeof path, "rm -rf '%s' '%s-DUMPS'", g_root, g_root);
    if (chdir("/") != 0 || system(path) != 0)
    {
        fprintf(stderr, "could not remove %s\n", g_root);
    }
    printf("%s\n", g_fails ? "FAILURES PRESENT" : "All dump debugger tests passed");
    return g_fails ? 1 : 0;
}
