/*
 * debugger.c - DAP debugger server: commands, stack traces, variables and thread control.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2025 Ronny Hansen
 */

#include "debugger.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sys/stat.h>
#include <time.h>

#include <pthread.h> /* the logpoint lock; emscripten has it too, with no threads */
#ifndef __EMSCRIPTEN__
#include <unistd.h>
#include <signal.h>
#include <stdatomic.h>
#endif

/* DAP headers first. (This order once avoided a clash between the system
   ulong typedef and cpu_types.h's; cpu_types.h no longer defines ulong.) */
#ifdef WITH_DEBUGGER
#include "../../external/libdap/libdap/include/dap_server.h"
#include "../../external/libdap/libdap/include/dap_server_cmds.h"
#include "../../external/libdap/libdap/include/dap_protocol.h"
#include "../../external/libsymbols/include/symbols.h"
#include "../../external/libsymbols/include/aout.h"
#endif

#include "log.h"
#include "../cpu/cpu_types.h"
#include "../cpu/cpu_protos.h"
#include "../cpu/expr_eval.h"
#include "../cpu/cpu_calls.h"

#ifdef WITH_DEBUGGER

#include "symbols_support.h"
#include "machine_types.h"
#include "machine_protos.h"
#include "devices_protos.h"

#include "ndlib_types.h"
#include "ndlib_protos.h"

#include "debugger_protos.h"

/* ================================================================
   WASM: Stubs for libdap functions (we include headers for types
   but do not link the library for WASM builds)
   ================================================================ */
#ifdef __EMSCRIPTEN__
#include <emscripten.h>

DAPServer *dap_server_create(const DAPServerConfig *c)
{
    (void)c;
    return NULL;
}
void dap_server_free(DAPServer *s)
{
    if (s)
    {
        free(s);
    }
}
int dap_server_start(DAPServer *s)
{
    (void)s;
    return 0;
}
int dap_server_stop(DAPServer *s)
{
    (void)s;
    return 0;
}
int dap_server_run(DAPServer *s)
{
    (void)s;
    return 0;
}
void dap_server_terminate(DAPServer *s, int sig)
{
    (void)s;
    (void)sig;
}
int dap_server_refuse(DAPServer *s, const char *reason)
{
    if (s && reason)
    {
        snprintf(s->refusal, sizeof(s->refusal), "%s", reason);
        LOG(LOG_CAT_DAP, LOG_INFO, "%s", reason);
    }
    return -1;
}
int dap_server_register_command_callback(DAPServer *s, DAPCommandType cmd, DAPCommandCallback cb)
{
    if (s && cmd >= 0 && cmd < DAP_CMD_MAX)
    {
        s->command_callbacks[cmd] = cb;
    }
    return 0;
}
int dap_server_send_response(DAPServer *s, DAPCommandType cmd, int seq, int req_seq, bool success,
                             cJSON *body)
{
    (void)s;
    (void)cmd;
    (void)seq;
    (void)req_seq;
    (void)success;
    (void)body;
    return 0;
}
int dap_server_send_event(DAPServer *s, const char *ev, cJSON *body)
{
    (void)s;
    (void)ev;
    (void)body;
    return 0;
}
int dap_server_send_output(DAPServer *s, const char *msg)
{
    (void)s;
    LOG(LOG_CAT_DAP, LOG_INFO, "%s", msg);
    return 0;
}
int dap_server_send_output_category(DAPServer *s, DAPOutputCategory cat, const char *msg)
{
    (void)s;
    (void)cat;
    LOG(LOG_CAT_DAP, LOG_INFO, "%s", msg);
    return 0;
}
int dap_server_send_stopped_event(DAPServer *s, const char *reason, const char *desc)
{
    (void)s;
    (void)reason;
    (void)desc;
    return 0;
}
/* Currently unused: nothing in this tree calls it. Kept deliberately. */
int dap_server_send_stopped_event_ex(DAPServer *s, const char *reason, const char *desc,
                                     const int *hit_bp_ids, int hit_bp_count)
{
    (void)s;
    (void)reason;
    (void)desc;
    (void)hit_bp_ids;
    (void)hit_bp_count;
    return 0;
}
int dap_server_send_process_event(DAPServer *s, const char *name, int pid, bool local,
                                  const char *method)
{
    (void)s;
    (void)name;
    (void)pid;
    (void)local;
    (void)method;
    return 0;
}
int dap_server_send_thread_event(DAPServer *s, const char *reason, int tid)
{
    (void)s;
    (void)reason;
    (void)tid;
    return 0;
}
int dap_server_send_terminated_event(DAPServer *s, bool restart)
{
    (void)s;
    (void)restart;
    return 0;
}
int dap_server_send_exited_event(DAPServer *s, int code)
{
    (void)s;
    (void)code;
    return 0;
}
int dap_server_set_capabilities(DAPServer *s, ...)
{
    (void)s;
    return 0;
}

char *base64_encode(const uint8_t *data, size_t len)
{
    (void)data;
    (void)len;
    return strdup("");
}

#endif /* __EMSCRIPTEN__ */

// Forward declarations for CPU breakpoint functions

// Define scope IDs
#define SCOPE_ID_LOCALS    1000
#define SCOPE_ID_REGISTERS 1001
#define SCOPE_ID_LEVELS    1002
// Variables at a fixed address, outside every routine: the GLOBAL lines of the .srcmap
// (the data-elements of a PLANC module; libsymbols srcmap_debug.c)
#define SCOPE_ID_GLOBALS   1003

// Expandable typed values get SCOPE_ID_VIEW_BASE + their number; the table is emptied at
// every scopes request (a new stop or another frame), so a reference holds while the client
// opens the tree of one stop.
#define SCOPE_ID_VIEW_BASE 3000
#define SCOPE_ID_VIEW_MAX  6000
// At most this many elements of one array are listed (the first ones)
#define VIEW_ARRAY_MAX_ELEMENTS 1024
static int s_view_count;

#define SCOPE_ID_INTERNAL_REGISTERS_READ  1010
#define SCOPE_ID_INTERNAL_REGISTERS_WRITE 1011

#define SCOPE_ID_STATUS_FLAGS 1100

#define SCOPE_ID_MEM_MMS 1200
#define SCOPE_ID_MEM_PT  1201
#define SCOPE_ID_MEM_APT 1202

// Per-PIL register sub-scopes. The "Interrupt levels" scope (SCOPE_ID_LEVELS)
// emits one expandable child per interrupt level whose variablesReference is
// SCOPE_ID_PIL_BASE+pil. cmd_variables() handles refs in this range by
// returning the full register bank for that PIL (STS, P, B, L, A, T, X, D).
#define SCOPE_ID_PIL_BASE 1300
#define SCOPE_ID_PIL_END  1315 // inclusive: 1300..1315 = PIL 0..15

#define NUM_SCOPES                                                                                 \
    9 // Locals, Globals, Registers, Levels, Internal read, Internal write, status flags, memory PT, memory APT

// DAP server instance
static DAPServer *g_dap_server;

// Global symbol table

static SymbolTables s_symbol_tables;

// Structure to hold the stack trace information
static StackTrace s_stack_trace;

// Source reference mapping for non-disk sources
typedef struct
{
    int sourceReference;
    char *filepath;
    char *content; // Cached content
} SourceReferenceMap;

static SourceReferenceMap *source_refs = NULL;
static int source_ref_count = 0;

// Console I/O capture support
#define MAX_CONSOLE_CAPTURES 8
#define CONSOLE_RING_SIZE    1024

// clang-format off
typedef struct {
    Device *device;                         /* Terminal device */
    int terminal_address;                   /* IOX address */
    CharacterDeviceOutputFunc original_output; /* Saved original callback */
    DAPServer *server;                      /* DAP server for sending events */
    volatile unsigned char ring[CONSOLE_RING_SIZE]; /* Ring buffer for captured chars */
    volatile int ring_head;                 /* Write position (CPU thread) */
    volatile int ring_tail;                 /* Read position (debugger thread) */
} ConsoleCapture;
// clang-format on

static ConsoleCapture console_captures[MAX_CONSOLE_CAPTURES];
static int console_capture_count = 0;

static void flush_console_output(void);

/*
 * Resolve a source filename to a full path using debugger_state.
 * Tries: exact path, source_path directory, then each source_paths entry.
 * Returns a strdup'd full path, or strdup(file) if unresolved.
 * Caller must free the result.
 */
static char *resolve_source_path(DAPServer *server, const char *file)
{
    struct stat st;

    if (!file)
    {
        return NULL;
    }

    /* Already an absolute path that exists? */
    if (file[0] == '/' && stat(file, &st) == 0)
    {
        return strdup(file);
    }

    /* Extract basename for searching */
    const char *basename = strrchr(file, '/');
    basename = basename ? basename + 1 : file;

    /* Try the main source_path directory */
    if (server->debugger_state.source_path)
    {
        const char *dir = server->debugger_state.source_path;
        const char *slash = strrchr(dir, '/');
        if (slash)
        {
            char buf[4096];
            int dirlen = (int)(slash - dir);
            snprintf(buf, sizeof(buf), "%.*s/%s", dirlen, dir, basename);
            if (stat(buf, &st) == 0)
            {
                return strdup(buf);
            }
        }
    }

    /* Try each source_paths entry with full relative path first */
    for (int i = 0; i < server->debugger_state.source_paths_count; i++)
    {
        char buf[4096];
        snprintf(buf, sizeof(buf), "%s/%s", server->debugger_state.source_paths[i], file);
        if (stat(buf, &st) == 0)
        {
            return strdup(buf);
        }
    }

    /* Try each source_paths entry with basename only */
    for (int i = 0; i < server->debugger_state.source_paths_count; i++)
    {
        char buf[4096];
        snprintf(buf, sizeof(buf), "%s/%s", server->debugger_state.source_paths[i], basename);
        if (stat(buf, &st) == 0)
        {
            return strdup(buf);
        }
    }

    /* Unresolved - return as-is */
    return strdup(file);
}

#ifdef __EMSCRIPTEN__
/* WASM: no threads, no atomics - no debugger thread to stop */
#else
/* Native (POSIX and Windows via winpthreads) - unified pthread + C11 atomics. */
#include <stdatomic.h>
#include <pthread.h>
static pthread_t s_debugger_thread;

// Add atomic flag for thread termination
static atomic_bool debugger_thread_should_exit = false;
static bool s_client_left; // disconnect was answered: serve the next client (BUGS D1)
static int s_serve_port; // debugger_serve(): the port; 0: the debugger of the booted machine
#endif /* __EMSCRIPTEN__ */

/* A launched program that waits for the client's configurationDone: until then the client is still
 * sending its breakpoints, and a program that ran already would be past them. */
static bool s_start_held;
/* The program of this session was loaded by a launch, so a restart can load it again. */
static bool s_program_loaded;
/* The client has been told that the session is over (exited and terminated), and is told once. */
static bool s_end_told;

#include "debugger_protos.h"
#include "debugger.h"
#include "../ndlib/nd_radix.h"
static int set_default_dap_capabilities(DAPServer *);


/// A source-line step (next, step in) that is in progress. The CPU is stepped one instruction, or to the
/// next map entry, and cmd_check_cpu_events steps again for as long as the program is still on the same
/// source line. One line is usually several instructions and several map entries (NPL: one entry for every
/// MAC statement), and a jump inside the line can leave it anywhere, so a single temporary breakpoint at the
/// next map entry is not the end of a line.
#define LINE_STEP_FILE_MAX   256
#define LINE_STEP_UNMAPPED_MAX 16   // instructions a step in may run after the call, to reach the first line of the callee
static struct
{
    bool active;
    StepType type;
    int line;
    char file[LINE_STEP_FILE_MAX];
    uint16_t start_pc;
    int unmapped;
    uint16_t prologue_start; // the code of a called C function before its first line, [start, end); end 0: none seen
    uint16_t prologue_end;
} s_line_step;

/* ---- The programs a client can attach to (debugger.h) ---- */

#define DUMP_REFUSAL                                                                               \
    "This is the dump of a program that has ended: it can be looked at, not run or changed"

#ifndef __EMSCRIPTEN__
typedef struct
{
    Nd100Cpu *cpu; /* NULL: a free entry */
    int number;
    char name[64];
    const char *stop_text; /* a dump; NULL for a program that runs */
} DebuggerProgram;

#define DEBUGGER_PROGRAMS_MAX 64
static DebuggerProgram s_programs[DEBUGGER_PROGRAMS_MAX];
/* Guards s_programs, s_attached and s_in_use. The callbacks take s_attached at their start (use_begin)
 * and a program is not removed while one runs. Never held while waiting for a CPU. */
static pthread_mutex_t s_programs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_programs_free = PTHREAD_COND_INITIALIZER;
static DebuggerProgram s_attached;      /* the program the client is on (cpu NULL: none) */
static int s_in_use;                    /* callbacks that run now */
static Nd100Cpu *s_leaving;             /* the program that is being removed */
static bool s_exit_pending;             /* tell its end to the client */
static int s_exit_code;
static bool s_attached_now;             /* libdap says "stopped" after every attach: set it right */
static bool s_dump_stop_pending;        /* tell the stop of the dump after the attach */

/* Around a callback: the thread works with the attached CPU, when the host named its programs, and
 * otherwise with the one the process has. Gives the CPU it worked with before. */
static Nd100Cpu *use_begin(void)
{
    pthread_mutex_lock(&s_programs_lock);
    s_in_use++;
    Nd100Cpu *const cpu = s_attached.cpu;
    pthread_mutex_unlock(&s_programs_lock);
#ifdef ND100X_CPU_LOCAL
    return cpu_bind(cpu);
#else
    (void)cpu;
    return cpu_bound();
#endif
}

static void use_end(Nd100Cpu *before)
{
    (void)cpu_bind(before);
    pthread_mutex_lock(&s_programs_lock);
    s_in_use--;
    pthread_cond_broadcast(&s_programs_free);
    pthread_mutex_unlock(&s_programs_lock);
}

static bool on_dump(void)
{
    pthread_mutex_lock(&s_programs_lock);
    const bool dump = s_attached.stop_text != NULL;
    pthread_mutex_unlock(&s_programs_lock);
    return dump;
}

/* Nothing to be held for a request: no program is attached while the host has named some, or what is
 * attached is a dump. */
static bool nothing_runs(void)
{
    pthread_mutex_lock(&s_programs_lock);
    bool nothing = s_attached.stop_text != NULL;
    for (int i = 0; !s_attached.cpu && i < DEBUGGER_PROGRAMS_MAX; i++)
    {
        nothing = nothing || s_programs[i].cpu != NULL;
    }
    pthread_mutex_unlock(&s_programs_lock);
    return nothing || !cpu_bound();
}

/* For a request the dump of an ended program cannot serve: true when it is refused, the sentence sent
 * to the client's console (libdap's own error texts are fixed). */
static bool dump_refuses(DAPServer *server)
{
    if (!on_dump())
    {
        return false;
    }
    dap_server_send_output_category(server, DAP_OUTPUT_STDERR, DUMP_REFUSAL "\n");
    return true;
}

/* Every breakpoint of a request is answered with the sentence. */
static bool dump_refuses_breakpoints(DAPBreakpoint *bps, int count)
{
    if (!on_dump())
    {
        return false;
    }
    for (int i = 0; i < count; i++)
    {
        bps[i].verified = false;
        bps[i].message = strdup(DUMP_REFUSAL);
    }
    return true;
}

static int program_add(Nd100Cpu *cpu, int number, const char *name, const char *stop_text)
{
    if (!cpu || number < 0)
    {
        return -1;
    }
    int at = -1;
    bool there = false;
    pthread_mutex_lock(&s_programs_lock);
    for (int i = 0; i < DEBUGGER_PROGRAMS_MAX; i++)
    {
        if (!s_programs[i].cpu)
        {
            at = at < 0 ? i : at;
        }
        else if (s_programs[i].cpu == cpu || s_programs[i].number == number)
        {
            there = true;
        }
    }
    const bool ok = at >= 0 && !there;
    if (ok)
    {
        s_programs[at].cpu = cpu;
        s_programs[at].number = number;
        s_programs[at].stop_text = stop_text;
        snprintf(s_programs[at].name, sizeof s_programs[at].name, "%s", name ? name : "");
    }
    pthread_mutex_unlock(&s_programs_lock);
    return ok ? 0 : -1;
}

int debugger_add_program(Nd100Cpu *cpu, int number, const char *name)
{
    return program_add(cpu, number, name, NULL);
}

int debugger_add_dump(Nd100Cpu *cpu, int number, const char *name, const char *stop_text)
{
    return program_add(cpu, number, name, stop_text ? stop_text : "");
}

/* What the debugger had put into the attached CPU's way is taken back. The CPU does not run, or has no
 * mark any more. */
static void leave_program(void)
{
    s_line_step.active = false;
    bkpt_manager_clear();
    bkpt_step_end();
    bkpt_watchpoint_clear();
    bkpt_phys_watchpoint_clear();
    cpu_ring_set_tracing(false, false, 0);
    memset(&s_stack_trace, 0, sizeof s_stack_trace);
}

void debugger_remove_program(Nd100Cpu *cpu, int exit_code)
{
    if (!cpu)
    {
        return;
    }
    pthread_mutex_lock(&s_programs_lock);
    s_leaving = cpu;
    while (s_in_use > 0)
    {
        pthread_cond_wait(&s_programs_free, &s_programs_lock);
    }
    if (s_attached.cpu == cpu)
    {
        if (!s_attached.stop_text)
        {
            nd_atomic_store_bool(&cpu->debugger_attached, false);
            nd_atomic_store(&cpu->debugger_turn, DEBUGGER_TURN_NONE);
            leave_program();
            s_exit_pending = true;
            s_exit_code = exit_code;
        }
        memset(&s_attached, 0, sizeof s_attached);
    }
    for (int i = 0; i < DEBUGGER_PROGRAMS_MAX; i++)
    {
        if (s_programs[i].cpu == cpu)
        {
            memset(&s_programs[i], 0, sizeof s_programs[i]);
        }
    }
    s_leaving = NULL;
    pthread_mutex_unlock(&s_programs_lock);
}

static bool is_leaving(const Nd100Cpu *cpu)
{
    pthread_mutex_lock(&s_programs_lock);
    const bool leaving = s_leaving == cpu;
    pthread_mutex_unlock(&s_programs_lock);
    return leaving;
}

/* The program an attach means: number is the client's (-1: none given). 1 with *out set; 0 with the
 * sentence in why; -1 when the host has named no programs (the one machine of nd100x). */
static int program_choose(int64_t number, DebuggerProgram *out, char *why, size_t why_max)
{
    int count = 0;
    bool found = false;
    char list[512] = "";
    for (int i = 0; i < DEBUGGER_PROGRAMS_MAX; i++)
    {
        const DebuggerProgram *const p = &s_programs[i];
        if (!p->cpu)
        {
            continue;
        }
        count++;
        const size_t at = strlen(list);
        snprintf(list + at, sizeof list - at, "%s%d %s", at ? ", " : "", p->number, p->name);
        if (number >= 0 ? p->number == number : p->cpu == s_attached.cpu)
        {
            *out = *p;
            found = true;
        }
    }
    if (found)
    {
        return 1;
    }
    if (count == 0)
    {
#ifdef ND100X_CPU_LOCAL
        snprintf(why, why_max, "There is no program to attach to\n");
        return 0;
#else
        return -1;
#endif
    }
    if (number >= 0)
    {
        snprintf(why, why_max, "There is no program %lld; the programs are: %s\n", (long long)number, list);
        return 0;
    }
    if (count > 1)
    {
        snprintf(why, why_max, "Name a program by its number in programContext; the programs are: %s\n",
                 list);
        return 0;
    }
    for (int i = 0; i < DEBUGGER_PROGRAMS_MAX; i++)
    {
        if (s_programs[i].cpu)
        {
            *out = s_programs[i];
        }
    }
    return 1;
}
#else
static bool on_dump(void)
{
    return false;
}
static bool nothing_runs(void)
{
    return !cpu_bound();
}
static bool dump_refuses(DAPServer *server)
{
    (void)server;
    return false;
}
static bool dump_refuses_breakpoints(DAPBreakpoint *bps, int count)
{
    (void)bps;
    (void)count;
    return false;
}
#endif /* __EMSCRIPTEN__ */

/*
 * The radix whole numbers are shown in. The real ND tools print them in octal (measured: the
 * ND-100 prints "PC=037613", a word as 6 digits with leading zeros), so octal is the default.
 * The forms, the same in every view (variables, registers, frame names, evaluate, logpoints):
 *   octal    the digits with the B suffix, filled with zeros to the width of the value as the
 *            ND-100 prints it: 6 digits for a word (177773B), 3 for a byte (141B)
 *   decimal  plain, signed where the value is signed (an INTEGER: -5)
 *   hex      the digits with the H suffix (ND style), filled to the width (4 digits for a word),
 *            and a 0 in front when the first digit is a letter, as the ND assemblers need it
 *            (0FFFBH)
 * A REAL is not a whole number and is always decimal. Index bounds and element names
 * ("(1:10)", "[3]") are source-level numbers and are decimal, as they are written in the
 * program. memoryReference and the other DAP ids are not shown text and do not change.
 * The radix comes from the launch/attach argument "radix", the custom request setRadix, and the
 * debug-console command "radix octal|decimal|hex"; a variables or evaluate request with
 * format {"hex": true} (VS Code "View as hex") is answered in hex.
 */
/* The forms and their text are in ndlib/nd_radix.h, shared with the console shell */
typedef nd_radix dbg_radix;
#define DBG_RADIX_OCTAL ND_RADIX_OCTAL
#define DBG_RADIX_DECIMAL ND_RADIX_DECIMAL
#define DBG_RADIX_HEX ND_RADIX_HEX

static dbg_radix s_radix = DBG_RADIX_OCTAL; /* the session's radix */
static int s_radix_override = -1; /* the radix of the request being answered, -1 for none */

static dbg_radix radix_now(void)
{
    return s_radix_override >= 0 ? (dbg_radix)s_radix_override : s_radix;
}

/* "octal", "decimal" or "hex" (any case) to *out; returns 0, or -1 for another word */
static int radix_from_word(const char *w, dbg_radix *out)
{
    return nd_radix_from_word(w, out);
}

static const char *radix_word(dbg_radix r)
{
    return nd_radix_word(r);
}

/* The text of a whole number of `bits` bits (1 to 32) in the radix of the moment; with
 * is_signed, decimal shows the top bit as the sign. */
static void num_text(char *out, size_t cap, uint32_t v, int bits, bool is_signed)
{
    nd_num_text(out, cap, v, bits, is_signed, radix_now());
}

/* A whole number typed by the user (setVariable): digits with a B suffix are octal, with an H
 * suffix or a 0x prefix hex, with a 0 prefix octal (the form read before), otherwise decimal,
 * with an optional minus sign. Returns 0, or -1 when the text is not a number. */
static int num_parse(const char *text, unsigned long *out)
{
    char buf[40];
    size_t n = text ? strlen(text) : 0;
    while (n > 0 && (text[n - 1] == ' ' || text[n - 1] == '\t'))
    {
        n--;
    }
    while (n > 0 && (*text == ' ' || *text == '\t'))
    {
        text++;
        n--;
    }
    if (n == 0 || n >= sizeof buf)
    {
        return -1;
    }
    memcpy(buf, text, n);
    buf[n] = '\0';
    bool neg = buf[0] == '-';
    char *d = neg ? buf + 1 : buf;
    size_t dl = strlen(d);
    int base = 10;
    if (dl > 1 && (d[dl - 1] == 'B' || d[dl - 1] == 'b'))
    {
        base = 8;
        d[--dl] = '\0';
    }
    else if (dl > 1 && (d[dl - 1] == 'H' || d[dl - 1] == 'h'))
    {
        base = 16;
        d[--dl] = '\0';
    }
    else if (dl > 2 && d[0] == '0' && (d[1] == 'x' || d[1] == 'X'))
    {
        base = 16;
        d += 2;
    }
    else if (dl > 1 && d[0] == '0')
    {
        base = 8;
    }
    char *end = NULL;
    unsigned long v = strtoul(d, &end, base);
    if (end == d || *end != '\0')
    {
        return -1;
    }
    *out = neg ? (unsigned long)(-(long)v) : v;
    return 0;
}

static int radix_from_session_argument(DAPServer *server);

/* libdap's frame names ("NAME +OFFSET @ADDRESS"): both numbers in the radix */
static void radix_frame_number(char *out, size_t cap, uint32_t value)
{
    num_text(out, cap, value, 16, false);
}

/* After the radix changed: VS Code asks again for what it shows (DAP "invalidated") */
static void radix_send_invalidated(DAPServer *server)
{
    cJSON *body = cJSON_CreateObject();
    cJSON *areas = cJSON_CreateArray();
    if (!body || !areas)
    {
        cJSON_Delete(body);
        cJSON_Delete(areas);
        return;
    }
    cJSON_AddItemToArray(areas, cJSON_CreateString("variables"));
    cJSON_AddItemToArray(areas, cJSON_CreateString("stacks"));
    cJSON_AddItemToObject(body, "areas", areas);
    dap_server_send_event(server, "invalidated", body);
}


#ifndef __EMSCRIPTEN__
// The handler SIGINT had before the debugger thread set its own; called from it, so that the host
// learns of the signal too. NULL: none that can be called.
static void (*volatile s_sigint_before)(int);

// Signal handler for the debugger thread
static void debugger_signal_handler(int sig)
{
    if (sig == SIGINT)
    {
        atomic_store(&debugger_thread_should_exit, true);
        void (*const before)(int) = s_sigint_before;
        if (before)
        {
            before(sig);
        }
    }
}

static void *debugger_thread(void *arg)
{
    (void)arg;
#ifdef _WIN32
    // Windows: plain signal() - no sigaction on MinGW CRT.
    void (*const was)(int) = signal(SIGINT, debugger_signal_handler);
    if (was != SIG_DFL && was != SIG_IGN && was != SIG_ERR)
    {
        s_sigint_before = was;
    }
#else
    // POSIX: sigaction for per-thread handling.
    struct sigaction sa;
    sa.sa_handler = debugger_signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    if (s_serve_port == 0) // the signals of a process with several programs are its own
    {
        struct sigaction was;
        if (sigaction(SIGINT, NULL, &was) == 0 && was.sa_handler != SIG_DFL &&
            was.sa_handler != SIG_IGN && was.sa_handler != debugger_signal_handler)
        {
            s_sigint_before = was.sa_handler;
        }
        sigaction(SIGINT, &sa, NULL);
    }
#endif

    int port = s_serve_port;
    if (port == 0)
    {
        port = gDebuggerPort > 0 ? gDebuggerPort : 4711;
    }
    int ret = s_serve_port != 0 ? 0 : debugger_ndx_server_init(port);
    if (ret != 0)
    {
        LOG(LOG_CAT_DAP, LOG_ERROR, "Failed to initialize DAP server\n");
        THREAD_RETURN(0);
    }

    LOG(LOG_CAT_DAP, LOG_INFO, "NDX debugger listening on port %d...\n", port);
    LOG(LOG_CAT_DAP, LOG_INFO, "Press Ctrl+C to exit\n");

    // Run the server's message processing loop with periodic checks for exit.
    // A client that leaves (a disconnect request, or its socket just closes) does not end
    // the loop, for the booted machine as for debugger_serve(): the machine runs on and the
    // next client is served. Before, the booted machine's loop ended with its first client
    // and asked the CPU to shut down, so a second client's initialize was never answered
    // (BUGS D1). The loop ends when debugger_stop_thread() asks it to, or on an error.
    while (true)
    {
        if (atomic_load(&debugger_thread_should_exit))
        {
            break;
        }

        if (!g_dap_server->is_running || s_client_left)
        {
            // The client has left, another one may come.
            // Only the client socket is closed: stopping and starting the server also
            // closed the listening socket, and a client that had connected in that
            // moment was reset ("Connection reset by peer", BUGS T3).
            s_client_left = false;
            s_start_held = false;
            s_program_loaded = false;
            s_end_told = false;
            g_dap_server->attached = false;
            if (dap_server_end_client(g_dap_server) != 0)
            {
                LOG(LOG_CAT_DAP, LOG_ERROR, "Error: DAP server could not end the client.\n");
                break;
            }
        }

        if (dap_server_run(g_dap_server) != 0)
        {
            LOG(LOG_CAT_DAP, LOG_ERROR, "Error: Server message loop failed.\n");
            break;
        }
        // Small sleep to prevent busy waiting
        sleep_ms(10); // Portable (POSIX nanosleep / Windows Sleep)
    }

    // Make sure CPU exits
    if (s_serve_port == 0)
    {
        cpu_set_run_mode(CPU_SHUTDOWN);
    }

    // Stop the server and transport
    dap_server_stop(g_dap_server);

    // Clean up before exiting
    dap_server_free(g_dap_server);
    g_dap_server = NULL;
    THREAD_RETURN(0);
}

void debugger_start(void)
{
    // Start the debugger thread via pthreads (libpthread on POSIX,
    // winpthreads on MinGW-w64 under Windows).
    pthread_create(&s_debugger_thread, NULL, debugger_thread, NULL);
}

int debugger_serve(int port)
{
    if (port <= 0 || port > 65535 || s_debugger_thread)
    {
        return -1;
    }
    debugger_install();
    s_serve_port = port;
    if (debugger_ndx_server_init(port) != 0)
    {
        s_serve_port = 0;
        return -1;
    }
    atomic_store(&debugger_thread_should_exit, false);
    if (pthread_create(&s_debugger_thread, NULL, debugger_thread, NULL) != 0)
    {
        s_debugger_thread = 0;
        (void)debugger_ndx_server_stop();
        s_serve_port = 0;
        return -1;
    }
    return 0;
}

/// @brief Terminate the DAP server
/// @param exit_code
void debugger_ndx_server_terminate(int sig)
{
    (void)sig;

    // Sends a terminated event to the client and terminate the DAP server
    dap_server_terminate(g_dap_server, 0);
}

/// @brief Stop the DAP server thread
void debugger_stop_thread(void)
{
    // Signal the thread to exit
    atomic_store(&debugger_thread_should_exit, true);

    // Wait for the thread to finish
    if (s_debugger_thread)
    {
        pthread_join(s_debugger_thread, NULL);
        s_debugger_thread = 0;
        s_serve_port = 0;
    }
}

#else /* __EMSCRIPTEN__ */

/* WASM: Initialize DAP server struct in-process, no thread/transport */
static int ndx_server_init_wasm(void);

void debugger_start(void)
{
    ndx_server_init_wasm();
}

void debugger_ndx_server_terminate(int sig)
{
    (void)sig;
}

void debugger_stop_thread(void)
{
    /* no thread to stop */
}

#endif /* __EMSCRIPTEN__ */

static const char *cpu_stop_reason_to_string(CpuStopReason r)
{
    switch (r)
    {
    case STOP_REASON_STEP:
        return "step";
    case STOP_REASON_BREAKPOINT:
        return "breakpoint";
    case STOP_REASON_EXCEPTION:
        return "exception";
    case STOP_REASON_PAUSE:
        return "pause";
    case STOP_REASON_ENTRY:
        return "entry";
    case STOP_REASON_GOTO:
        return "goto";
    case STOP_REASON_FUNCTION_BREAKPOINT:
        return "function breakpoint";
    case STOP_REASON_DATA_BREAKPOINT:
        return "data breakpoint";
    case STOP_REASON_INSTRUCTION_BREAKPOINT:
        return "instruction breakpoint";
    default:
        return "pause";
    }
}

static int cmd_wait_for_debugger(DAPServer *server)
{
    (void)server;
#ifdef __EMSCRIPTEN__
    /* WASM: single-threaded, just request pause */
    (void)server;
    cpu_set_debugger_request_pause(true);
    cpu_set_debugger_control_granted(true);
    return 0;
#else
    int cnt = 0;
    int max_cnt = 10000; // 10000 * 1ms = 10s
    // Tell CPU thread we want it to pause
    if (nothing_runs())
    {
        return 0;
    }
    if (cpu_get_run_mode() == CPU_SHUTDOWN)
    {
        return -1; // CPU is shutting down, no need to pause
    }

    cpu_set_debugger_request_pause(true);

    // Now wait until CPU acknowledges and grants control, or stands in the wait of a monitor call
    while (!cpu_get_debugger_control_granted() && !cpu_debugger_in_wait())
    {
        if (cpu_get_run_mode() == CPU_SHUTDOWN || is_leaving(cpu_bound()))
        {
            cpu_set_debugger_request_pause(false);
            return -1; // the program has ended meanwhile
        }
        sleep_ms(1); // small sleep to avoid busy spin (1ms)
        cnt++;
        if (cnt > max_cnt)
        {
            // the request is taken back: left standing, the CPU would stop for it later, with
            // nobody there to let it go on
            cpu_set_debugger_request_pause(false);
            return -1;
        }
    }

    // CPU is paused; debugger now owns control
    return 0;
#endif
}

static int cmd_release_debugger(DAPServer *server)
{
    (void)server;
    if (nothing_runs())
    {
        return 0;
    }
    // Release debugger's request to pause (let CPU decide to run/step)
    cpu_set_debugger_request_pause(false);

    // Notify CPU thread that debugger control is released
    cpu_set_debugger_control_granted(false);

    return 0;
}

static int step_cpu_once(DAPServer *server, StepType step_type);

/// @brief The source line of an address: STABS first (C programs), then the source map (NPL, MAC), then a.out.
/// @param pc The address
/// @param line Receives the 1-based line, 0 when the address has no line
/// @param file Receives the file name, NULL when the address has no line
static void source_line_at(uint16_t pc, int *line, const char **file)
{
    *line = 0;
    *file = NULL;
    if (s_symbol_tables.symbol_table_stabs)
    {
        *line = symbols_get_line(s_symbol_tables.symbol_table_stabs, pc);
        *file = symbols_get_file(s_symbol_tables.symbol_table_stabs, pc);
    }
    if ((!*line || !*file) && s_symbol_tables.symbol_table_map)
    {
        *line = symbols_get_line(s_symbol_tables.symbol_table_map, pc);
        *file = symbols_get_file(s_symbol_tables.symbol_table_map, pc);
    }
    if ((!*line || !*file) && s_symbol_tables.symbol_table_aout)
    {
        *line = symbols_get_line(s_symbol_tables.symbol_table_aout, pc);
        *file = symbols_get_file(s_symbol_tables.symbol_table_aout, pc);
    }
}

/// @brief Is the address inside cret, the epilogue helper that every compiled C function leaves through?
/// Same range as the cret case of STEP_OUT (cret.s is 8 words), found the same way: a.out symbols, then the map.
static bool in_cret(uint16_t pc)
{
    const symbol_entry_t *cret_sym = NULL;
    if (s_symbol_tables.symbol_table_aout)
    {
        cret_sym = symbols_lookup_by_name(s_symbol_tables.symbol_table_aout, "cret");
    }
    if (!cret_sym && s_symbol_tables.symbol_table_map)
    {
        cret_sym = symbols_lookup_by_name(s_symbol_tables.symbol_table_map, "cret");
    }
    return cret_sym && pc >= cret_sym->address && pc < cret_sym->address + 8;
}

/// @brief Is a table's line entry at exactly this address?
static bool has_line_entry_at(const symbol_table_t *table, uint16_t pc)
{
    if (!table)
    {
        return false;
    }
    for (size_t i = 0; i < table->count; i++)
    {
        if (table->entries[i].type == SYMBOL_TYPE_LINE && table->entries[i].address == pc)
        {
            return true;
        }
    }
    return false;
}

/// @brief The lowest line entry above an address and not above the end of its function, 0 when there is none
static uint16_t first_line_above(const symbol_table_t *table, uint16_t pc, uint16_t end)
{
    uint16_t best = 0;
    if (!table)
    {
        return 0;
    }
    for (size_t i = 0; i < table->count; i++)
    {
        const symbol_entry_t *e = &table->entries[i];
        if (e->type == SYMBOL_TYPE_LINE && e->address > pc && e->address <= end && (!best || e->address < best))
        {
            best = e->address;
        }
    }
    return best;
}

/// @brief Is the address in the code that a called C function runs before its first source line?
/// A compiled C function starts with its csav call and the first line comes after that, and the line lookup of
/// those addresses finds the last line of whatever lies before the function. Found when a step in lands on
/// the first word of a function that has no line entry there; the range is kept while the step goes on.
static bool in_function_prologue(uint16_t pc)
{
    if (s_line_step.prologue_end != 0)
    {
        return pc >= s_line_step.prologue_start && pc < s_line_step.prologue_end;
    }
    const symbol_function_t *fn =
        s_symbol_tables.debug_info ? symbols_find_function_at(s_symbol_tables.debug_info, pc) : NULL;
    if (!fn || fn->start_address != pc || has_line_entry_at(s_symbol_tables.symbol_table_stabs, pc) ||
        has_line_entry_at(s_symbol_tables.symbol_table_map, pc))
    {
        return false;
    }
    uint16_t stabs_first = first_line_above(s_symbol_tables.symbol_table_stabs, pc, fn->end_address);
    uint16_t map_first = first_line_above(s_symbol_tables.symbol_table_map, pc, fn->end_address);
    uint16_t first = stabs_first;
    if (map_first && (!first || map_first < first))
    {
        first = map_first;
    }
    if (!first)
    {
        return false;
    }
    s_line_step.prologue_start = pc;
    s_line_step.prologue_end = first;
    return true;
}

/// @brief After a stop: is the step finished?
/// @return true when the stop was a step that is still inside the source line it started on, and the CPU
///         has been started again; false when the stop is to be reported
static bool line_step_continue(DAPServer *server, CpuStopReason reason)
{
    int line = 0;
    const char *file = NULL;
    if (!s_line_step.active)
    {
        return false;
    }
    if (reason != STOP_REASON_STEP)
    {
        // a user breakpoint, a pause, an exception: the step is over and the stop is reported as it is
        s_line_step.active = false;
        return false;
    }
    source_line_at(gPC, &line, &file);
    // The last line of a C function jumps into cret: the step goes on to the caller, as step out does
    // inside cret, instead of stopping on the lines of cret.s.
    if (in_cret(gPC) && !in_cret(s_line_step.start_pc))
    {
        cpu_set_stop_reason(STOP_REASON_NONE);
        if (step_cpu_once(server, STEP_OUT) == 0)
        {
            return true;
        }
    }
    // A step in lands on the entry of a C function, before its first line (csav runs first): go on, calls
    // stepped over, until a line is reached.
    else if (s_line_step.type == STEP_IN && s_line_step.unmapped < LINE_STEP_UNMAPPED_MAX && in_function_prologue(gPC))
    {
        s_line_step.unmapped++;
        cpu_set_stop_reason(STOP_REASON_NONE);
        if (step_cpu_once(server, STEP_OVER) == 0)
        {
            return true;
        }
    }
    // Still on the line it started on: go on. A loop that stays on the line (also one that comes back to the
    // first instruction of the line) is part of the line, and a line that never ends is left by a pause or a
    // breakpoint, which end the step above (reason other than a step).
    else if (line == s_line_step.line && file && !strcmp(file, s_line_step.file))
    {
        cpu_set_stop_reason(STOP_REASON_NONE);
        if (step_cpu_once(server, s_line_step.type) == 0)
        {
            return true;
        }
    }
    s_line_step.active = false;
    return false;
}

/* -- Logpoints -- */

/* The texts of logpoints hit on the CPU thread, sent by cmd_check_cpu_events as output events
 * (a send from the CPU thread would race the DAP thread on the socket). */
static pthread_mutex_t s_log_lock = PTHREAD_MUTEX_INITIALIZER;
static char s_log_buf[8192];
static size_t s_log_len = 0;

/* A logpoint in a loop is reached hundreds of thousands of times a second, more than a client can
 * show or read. So many lines go out in one second; the others are counted, and one line tells how
 * many they were. */
#define LOG_LINES_A_SECOND 100
static time_t s_log_second; /* the second (of a clock that is never set back) being counted */
static int s_log_lines;     /* lines queued in it */
static unsigned long s_log_left_out; /* lines left out and not told of yet */

/// @brief The seconds of a clock that is never set back
static time_t log_clock(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}

/// @brief Put text at the end of the log buffer; false when it does not fit. s_log_lock is held.
static bool log_put_locked(const char *text, size_t length)
{
    if (s_log_len + length >= sizeof s_log_buf)
    {
        return false;
    }
    memcpy(s_log_buf + s_log_len, text, length + 1);
    s_log_len += length;
    return true;
}

/// @brief Begin a new second when it is time, and tell of the lines left out before. s_log_lock is held.
static void log_second_locked(void)
{
    const time_t now = log_clock();
    if (now == s_log_second)
    {
        return;
    }
    s_log_second = now;
    s_log_lines = 0;
    if (s_log_left_out > 0)
    {
        char note[96];
        const int n = snprintf(note, sizeof note,
                               "%lu log point lines left out (at most %d a second are shown)\n",
                               s_log_left_out, LOG_LINES_A_SECOND);
        if (n > 0 && log_put_locked(note, (size_t)n))
        {
            s_log_left_out = 0;
        }
    }
}

static void dbg_flush_log(DAPServer *server)
{
    char out[sizeof s_log_buf];
    pthread_mutex_lock(&s_log_lock);
    log_second_locked();
    size_t n = s_log_len;
    if (n)
    {
        memcpy(out, s_log_buf, n + 1);
    }
    s_log_len = 0;
    pthread_mutex_unlock(&s_log_lock);
    if (n)
    {
        dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE, out);
    }
}

/// @brief Tell the client, once in a session, that the program and the session are over
/// @param terminated false when the caller's answer brings the terminated event itself
static void tell_end(DAPServer *server, int code, bool terminated)
{
    if (s_end_told)
    {
        return;
    }
    s_end_told = true;
    dap_server_send_exited_event(server, code);
    if (terminated)
    {
        dap_server_send_terminated_event(server, false);
    }
}

static int cmd_check_cpu_events(DAPServer *server)
{
    // Flush any buffered console output (from CPU thread ring buffers)
    flush_console_output();
    dbg_flush_log(server);

#ifndef __EMSCRIPTEN__
    pthread_mutex_lock(&s_programs_lock);
    const DebuggerProgram at = s_attached;
    const bool ended = s_exit_pending;
    const int code = s_exit_code;
    s_exit_pending = false;
    pthread_mutex_unlock(&s_programs_lock);
    if (ended)
    {
        tell_end(server, code, true);
        return 0;
    }
    if (!cpu_bound())
    {
        return 0;
    }
    if (s_attached_now)
    {
        /* handle_attach has marked the program as stopped; one that runs can be paused */
        s_attached_now = false;
        server->debugger_state.has_stopped = cpu_get_run_mode() != CPU_RUNNING;
    }
    if (at.stop_text)
    {
        if (s_dump_stop_pending && dap_server_send_stopped_event(server, "exception", at.stop_text) == 0)
        {
            s_dump_stop_pending = false;
            server->debugger_state.has_stopped = true;
            dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE, at.stop_text);
        }
        return 0;
    }
#endif

    CpuStopReason reason = cpu_get_stop_reason();
    if (reason != STOP_REASON_NONE)
    {
        /* the reason may be set inside an instruction (a watchpoint): the registers are read when the
         * CPU has left it */
        if (cmd_wait_for_debugger(server) != 0)
        {
            return 0;
        }
        if (line_step_continue(server, reason))
        {
            cmd_release_debugger(server);
            return 0; // still on the line: no stop to report yet
        }
        const char *dap_reason_str = cpu_stop_reason_to_string(reason);

        // Get current source location for detailed context
        int line = 0;
        const char *file = NULL;
        source_line_at(gPC, &line, &file);

        // Create detailed stop message
        char description[256];
        if (line > 0 && file)
        {
            char pcs[24];
            num_text(pcs, sizeof pcs, gPC, 16, false);
            snprintf(description, sizeof(description), "Stopped at %s:%d (PC=%s)", file, line,
                     pcs);
        }
        else
        {
            char pcs[24];
            num_text(pcs, sizeof pcs, gPC, 16, false);
            snprintf(description, sizeof(description), "Stopped at PC=%s", pcs);
        }

        if (dap_server_send_stopped_event(server, dap_reason_str, description) == 0)
        {
            server->debugger_state.has_stopped = true;
            // Message sent successfully, now clear the stop reason
            cpu_set_stop_reason(STOP_REASON_NONE);
            // Log to console with detailed info
            dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE, description);
        }
        cmd_release_debugger(server);
    }

    return 0;
}

/* The CPU is stopped and no program waits at its start: "continue" and the steps are refused. */
static bool nothing_to_start(void)
{
    return cpu_get_run_mode() == CPU_STOPPED && !cpu_start_is_held();
}

static void ensure_cpu_running(void)
{
    CPURunMode run_mode = cpu_get_run_mode();
    // CPU_STOPPED: a program the shell holds at its start (nothing_to_start has looked)
    if ((run_mode == CPU_PAUSED) || (run_mode == CPU_BREAKPOINT) || (run_mode == CPU_STOPPED))
    {
        // CPU is paused, so we need to resume it
        cpu_set_run_mode(CPU_RUNNING);
#ifndef __EMSCRIPTEN__
        dap_server_send_output_category(g_dap_server, DAP_OUTPUT_CONSOLE,
                                        "Switched CPU to running mode\n");
#endif
    }
}

/********************************** INSTRUCTION ANALYSIS ***********************************/

/// @brief Check if instruction is a procedure call (JPL or similar)
/// @param operand The instruction word
/// @return true if instruction is a call, false otherwise
static bool is_procedure_call(uint16_t operand)
{
    // JPL instruction - Jump and Link (procedure call)
    // Format: 0134xxx (octal), where xxx includes addressing mode and displacement
    // JPL saves return address to L register: L = PC
    // This is the primary procedure call instruction in ND-100
    if ((operand & 0xF800) == 0134000)
    {
        return true;
    }

    // Note: ENTR (0140135) is NOT a call instruction
    // ENTR sets up a stack frame INSIDE a function but doesn't jump/call
    // It just advances PC by 2 after setting up the frame
    // The actual call happens via JPL before ENTR is executed

    return false;
}

/// @brief Trap-free debugger read of a DATA word, mirroring the CPU's own
///        data mapping.
///
/// The plain ReadVirtualMemory() path routes through mapVirtualToPhysical ->
/// checkPageProtection, which on an unmapped/protected address raises an
/// emulated PF/MPV -> interrupt(14) -> longjmp(cpu_jmp_buf). Fired from inside
/// a DAP command handler that longjmp tears out of the handler and trips the
/// stack protector ("stack smashing detected"). These helpers use the trap-free
/// Dbg_* accessors instead (they return -1 on a bad page and raise no trap).
///
/// mapVirtualToPhysical selects the alternative page table (D-space) only when
/// (STS_PAGE_TABLE_MODE_IS_SET && UseAPT); the CPU accesses data with UseAPT=true. So a faithful
/// data read is: split-I/D on -> D-space, otherwise the normal page table
/// (which the I-space accessor selects). This matches ReadVirtualMemory(addr,
/// true) in every mode, without the trap.
static int dbg_read_data(uint16_t addr)
{
    return STS_PAGE_TABLE_MODE_IS_SET ? Dbg_ReadVirtualMemoryDSpace(addr)
                                      : Dbg_ReadVirtualMemoryISpace(addr);
}

static void dbg_write_data(uint16_t addr, uint16_t value)
{
    if (STS_PAGE_TABLE_MODE_IS_SET)
    {
        Dbg_WriteVirtualMemoryDSpace(addr, value);
    }
    else
    {
        Dbg_WriteVirtualMemoryISpace(addr, value);
    }
}

/// @brief Get the target address of a JPL instruction
/// @param pc Current program counter
/// @param operand JPL instruction word
/// @return Target address (simplified P-relative calculation)
/// @note This is a simplified version. Full implementation would need CPU register access
///       for all 8 addressing modes. See New_GetEffectiveAddr() in cpu.c for complete logic.
static uint16_t get_jpl_target_address(uint16_t pc, uint16_t operand)
{
    // JPL format: bits 15-11 = opcode (0134x)
    //             bits 10-8  = addressing mode (X, I, B flags)
    //             bits 7-0   = 8-bit signed displacement

    // Extract 8-bit displacement and sign-extend to 16 bits
    int8_t disp = (int8_t)(operand & 0xFF);
    uint16_t displacement = (uint16_t)(int16_t)disp;

    // Extract addressing mode flags
    // Bit 10 (X): Index by X register
    // Bit 9  (I): Indirect addressing
    // Bit 8  (B): Base-relative (vs P-relative)
    bool flag_x = (operand >> 10) & 1;
    bool flag_i = (operand >> 9) & 1;
    bool flag_b = (operand >> 8) & 1;

    // Compute base effective address
    uint16_t ea;
    if (flag_b)
    {
        ea = gB + displacement; // B-relative
    }
    else
    {
        ea = pc + displacement; // P-relative
    }

    // Apply indirect: read target address from memory (trap-free; see dbg_read_data)
    if (flag_i)
    {
        ea = dbg_read_data(ea);
    }

    // Apply indexing: add X register
    if (flag_x)
    {
        ea += gX;
    }

    return ea;
}

/// @brief Where a frame of the stack trace stands, while the CPU is stopped
/// @param index Its place in s_stack_trace.frames
/// @return gPC for the innermost frame, otherwise the address of the call it waits for
static uint16_t stack_frame_pc(int index)
{
    return index == s_stack_trace.current_frame ? gPC : s_stack_trace.frames[index].pc;
}

/// @brief Find the memory address of the return address of the current stack frame.
/// @return The memory address of the return address of the current stack frame. -1 if no return address is found.
int32_t debugger_find_stack_return_address(void)
{
    // Check if we have any frames at all
    if (s_stack_trace.frame_count == 0)
    {
        // No frames, so we can't find a return address
        return -1;
    }

    // Get the return address of the previous frame
    return s_stack_trace.frames[s_stack_trace.current_frame].return_address;
}

/// @brief Update the entry point of the JPL instruction
/// @param pc Program counter of the JPL instruction
/// @param operand Operand of the JPL instruction
void debugger_update_jpl_entrypoint(uint16_t ea)
{
    if (s_stack_trace.frame_count == 0)
    {
        return;
    }

    // Update the entry point of the JPL instruction
    s_stack_trace.frames[s_stack_trace.current_frame].entry_point = ea;
}

/// @brief Called by the CPU before executing an instruction
/// @details This function is called by the CPU before executing an instruction that can be a call, a
/// return or a jump (cpu_calls_concerns); the others change nothing here. The innermost frame's place
/// is therefore gPC when the CPU stands still, not the pc kept in it (stack_frame_pc).
/// It builds the stack trace and sends it to the DAP server.
void debugger_build_stack_trace(uint16_t pc, uint16_t operand)
{

    // Check for different call types.
    // 'operand' is the instruction already fetched at 'pc' by the CPU, so we
    // decode it directly here instead of re-reading memory (two MMU-translated
    // I-space reads per instruction) via is_c_function_prologue/epilogue().
    bool is_jpl = ((operand & 0xF800) == 0134000);
    bool is_exit = (operand == 0146142);

    // ND-100 C calling convention: ENTR (0140135) enters a stack frame,
    // LEAVE (0140136) / ELEAV (0140137) return from one.
    bool is_c_call = (operand == 0140135);
    bool is_c_return = (operand == 0140136 || operand == 0140137);

    // Is this the first frame?
    if (s_stack_trace.frame_count == 0)
    {
        s_stack_trace.frame_count = 1;
        s_stack_trace.current_frame = 0;

        // Add the root frame to our circular buffer
        s_stack_trace.frames[s_stack_trace.current_frame].operand = operand;
        s_stack_trace.frames[s_stack_trace.current_frame].return_address = pc;
        s_stack_trace.frames[s_stack_trace.current_frame].entry_point = pc;
        s_stack_trace.frames[s_stack_trace.current_frame].pc = pc;
    }

    // Handle function calls (JPL or C calling convention)
    if (is_jpl || is_c_call)
    {
        // Create new stack frame
        // Calculate the return address (next instruction after call)
        uint16_t return_address = pc + 1; // Both JPL and typical C calls return to next instruction

        // The caller stands at its call for as long as the routine runs
        s_stack_trace.frames[s_stack_trace.current_frame].pc = pc;

        s_stack_trace.current_frame = (s_stack_trace.current_frame + 1) % MAX_STACK_FRAMES;
        if (s_stack_trace.frame_count < MAX_STACK_FRAMES)
        {
            s_stack_trace.frame_count++;
        }

        // Add the new frame to our circular buffer
        s_stack_trace.frames[s_stack_trace.current_frame].pc = pc;
        s_stack_trace.frames[s_stack_trace.current_frame].operand = operand;
        s_stack_trace.frames[s_stack_trace.current_frame].return_address = return_address;
        s_stack_trace.frames[s_stack_trace.current_frame].entry_point =
            0; // the address where JPL will jump to (will be updated when JPL is executed)

        return;
    }
    // Handle function returns (EXIT or C return)
    else if (is_exit || is_c_return)
    {
        // Remove the last frame from stack
        if (s_stack_trace.frame_count > 1)
        {
            // Clear the current frame
            s_stack_trace.frames[s_stack_trace.current_frame].pc = 0;
            s_stack_trace.frames[s_stack_trace.current_frame].operand = 0;
            s_stack_trace.frames[s_stack_trace.current_frame].return_address = 0;
            s_stack_trace.frames[s_stack_trace.current_frame].entry_point = 0;

            // Move back one frame
            s_stack_trace.current_frame =
                (s_stack_trace.current_frame - 1 + MAX_STACK_FRAMES) % MAX_STACK_FRAMES;
            s_stack_trace.frame_count--;
        }

        return;
    }
    else
    {
        s_stack_trace.frames[s_stack_trace.current_frame].pc = pc;
    }
}

/// @brief Arm the end of a step over a call: the link and the word after it
/// @param link The link of the call (L after the JPL: the word after the JPL)
/// @param pil Level of the program the step belongs to
/// @param pcr PCR of the program the step belongs to
/// @details An ND-100 routine comes back at its link (EXIT copies L to P) or one word after it,
///          a skip return that passes over the word after the call. A PLANC call has a word
///          after it, JPL I to 5ERET, that only an ERRETURN runs; its normal return is one word
///          after the link. Both are armed, and the first one the program reaches ends the
///          step and removes the other (bkpt_check_hit).
/// @param after_call The step ends only when no call with this number or a higher one is open: a
///          routine that calls itself comes past the same link once for every inner return, and
///          those are not the return the step waits for (cpu_calls.h)
static void arm_call_return(uint16_t link, int8_t pil, int32_t pcr, uint64_t after_call)
{
    bkpt_manager_add_return(link, pil, pcr, after_call);
    bkpt_manager_add_return((uint16_t)(link + 1), pil, pcr, after_call);
}

/// @brief Step the CPU by the given step type: for next and step in by line, until the source line changes
/// @param server The DAP server instance
/// @param step_type The type of step to take
/// @return 0 on success, -1 on failure
int debugger_step_cpu(DAPServer *server, StepType step_type)
{
    int line = 0;
    const char *file = NULL;

    if (!server)
    {
        return -1;
    }
    if (nothing_to_start())
    {
        return dap_server_refuse(server, "No program is loaded that can run");
    }
    s_line_step.active = false;
    if ((step_type == STEP_OVER || step_type == STEP_IN) &&
        (server->current_command.context.step.granularity == DAP_STEP_GRANULARITY_LINE ||
         server->current_command.context.step.granularity == DAP_STEP_GRANULARITY_STATEMENT))
    {
        source_line_at(gPC, &line, &file);
        if (line > 0 && file)
        {
            s_line_step.type = step_type;
            s_line_step.line = line;
            snprintf(s_line_step.file, sizeof s_line_step.file, "%s", file);
            s_line_step.start_pc = gPC;
            s_line_step.unmapped = 0;
            s_line_step.prologue_end = 0;
            s_line_step.active = true;
        }
    }
    int result = step_cpu_once(server, step_type);
    if (result != 0)
    {
        s_line_step.active = false; // nothing was started
    }
    if (result == 0)
    {
        // The target runs now. libdap keeps has_stopped true after a step request until the next stopped event, and a
        // pause is refused as "already paused" for as long as it is: a step that does not end (a loop on one line)
        // could not be paused. cmd_check_cpu_events sets it again when the step ends.
        server->debugger_state.has_stopped = false;
    }
    return result;
}

/// @brief One step of the given type, as the debugger front end does it (see debugger_step_cpu)
/// @param server The DAP server instance
/// @param step_type The type of step to take
/// @return 0 on success, -1 on failure
static int step_cpu_once(DAPServer *server, StepType step_type)
{
    if (!server)
    {
        return -1;
    }

    uint16_t current_pc = gPC;
    uint16_t target_pc = 0;
    bool stepping_to_line = false;

    // A step belongs to the program it starts in: its level and its PCR (the page tables).
    // Under SINTRAN the monitor and other programs run on the same addresses in between
    // (other levels, or other page tables on the same level); the single step and the
    // temporary breakpoints below end only on an instruction of this program.
    int8_t step_pil = (int8_t)gPIL;
    int32_t step_pcr = bkpt_current_pcr();

    // Temporary breakpoints left by an earlier step that a pause or a breakpoint ended belong
    // to that step, not to this one.
    bkpt_manager_clear_type(BP_TYPE_TEMPORARY);

    // Access the step command context
    StepCommandContext *ctx = &server->current_command.context.step;

    char log_message[256];

    // Step over - step to next line (F10)
    if (step_type == STEP_OVER)
    {

        // Implement special handling for EXIT instruction (P = L)
        if (g_reg->myreg_IR == 014614)
        {
            // EXIT copies L to P, so L IS the return address
            uint16_t return_address = gL;
            if (return_address == 0)
            {
                return -1;
            }

            bkpt_manager_add_ctx(return_address, BP_TYPE_TEMPORARY, NULL, NULL, NULL, step_pil,
                                 step_pcr);
            ensure_cpu_running();
            return 0;
        }

        // Implement special handling for JMP, Conditional Jumps and SKP
        if (cpu_instruction_is_jump())
        {
            // Tell breakpoint manager to step one instruction
            bkpt_manager_step_one_ctx(step_pil, step_pcr);
            ensure_cpu_running();
            return 0;
        }

        // Check if current instruction is a procedure call (JPL)
        uint16_t current_operand = Dbg_ReadVirtualMemoryISpace(current_pc);
        if (is_procedure_call(current_operand))
        {
            // Resolve JPL target to determine return address.
            // C calls via csav: JPL sets L = pc+1 (pointing to .word NNN),
            // csav increments L past the .word, EXIT returns to pc+2.
            // Leaf calls: JPL sets L = pc+1, EXIT returns to pc+1.
            uint16_t call_target = get_jpl_target_address(current_pc, current_operand);
            uint16_t return_addr = current_pc + 1;

            // Check if calling csav (C calling convention)
            const symbol_entry_t *csav_sym = NULL;
            if (s_symbol_tables.symbol_table_aout)
            {
                csav_sym = symbols_lookup_by_name(s_symbol_tables.symbol_table_aout, "csav");
            }
            if (!csav_sym && s_symbol_tables.symbol_table_map)
            {
                csav_sym = symbols_lookup_by_name(s_symbol_tables.symbol_table_map, "csav");
            }

            if (csav_sym && call_target == csav_sym->address)
            {
                return_addr = current_pc + 2; // skip JPL + .word NNN
                snprintf(log_message, sizeof(log_message),
                         "Stepping over function call, return at %06o\n", return_addr);
                dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE, log_message);
                bkpt_manager_add_return(return_addr, step_pil, step_pcr, cpu_calls_next_number());
                ensure_cpu_running();
                return 0;
            }

            // Any other call comes back at the link (L = pc+1, EXIT) or one word after it (a
            // skip return). PLANC calls do both: the word after the call is JPL I to 5ERET, run
            // only by an ERRETURN, and a normal return comes back one word after the link
            // (measured: 5UTI4 called at 000555 in N100A returns to 000557 with COPY SX DP;
            // new-planc docs/be-nd100/code-patterns.md). The step ends at whichever comes first.
            snprintf(log_message, sizeof(log_message),
                     "Stepping over function call, return at %06o or %06o\n", return_addr,
                     (uint16_t)(return_addr + 1));
            dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE, log_message);
            // The JPL that runs next gets the next number: the step ends when that call is closed.
            arm_call_return(return_addr, step_pil, step_pcr, cpu_calls_next_number());
            ensure_cpu_running();
            return 0;
        }

        // If we have symbol table and want to step by line
        // CRITICAL FIX: Check STABS first, then MAP
        // A step that is following a source line (s_line_step) goes one instruction at a time and
        // cmd_check_cpu_events decides at every stop whether the line has ended: a temporary breakpoint at
        // the next map entry would be passed by a jump, and one line has several map entries.
        if (!s_line_step.active &&
            (s_symbol_tables.symbol_table_stabs || s_symbol_tables.symbol_table_map) &&
            ((ctx->granularity == DAP_STEP_GRANULARITY_LINE) ||
             (ctx->granularity == DAP_STEP_GRANULARITY_STATEMENT)))
        {
            // Try STABS first (for C programs with STABS debug info)
            if (s_symbol_tables.symbol_table_stabs)
            {
                target_pc =
                    symbols_get_next_line_address(s_symbol_tables.symbol_table_stabs, current_pc);

                if (target_pc != 0 && target_pc != current_pc)
                {
                    stepping_to_line = true;
                    snprintf(log_message, sizeof(log_message),
                             "Stepping to next line at address %06o (from STABS)\n", target_pc);
                    dap_server_send_output(server, log_message);
                }
            }

            // Try MAP if STABS didn't work (for assembly programs)
            if ((!stepping_to_line) && s_symbol_tables.symbol_table_map)
            {
                target_pc =
                    symbols_get_next_line_address(s_symbol_tables.symbol_table_map, current_pc);

                if (target_pc != 0 && target_pc != current_pc)
                {
                    stepping_to_line = true;
                    snprintf(log_message, sizeof(log_message),
                             "Stepping to next line at address %06o (from MAP)\n", target_pc);
                    dap_server_send_output(server, log_message);
                }
            }
        }

        // Guard: symbols_get_next_line_address() matches the next line entry by
        // FILENAME only, unbounded across the global line table. In an overlaid
        // kernel a file has line entries at several disjoint address ranges, so
        // the "next line" can resolve to a different overlay copy of the same
        // file far from here (observed: step_over jumping into a monitor/overlay
        // routine). If the target leaves the current C function's range, don't
        // trust it -- fall back to a single instruction step.
        if (stepping_to_line && target_pc != 0 && s_symbol_tables.debug_info)
        {
            symbol_function_t *cur_fn =
                symbols_find_function_at(s_symbol_tables.debug_info, current_pc);
            if (cur_fn && (target_pc < cur_fn->start_address || target_pc > cur_fn->end_address))
            {
                snprintf(
                    log_message, sizeof(log_message),
                    "Next-line target %06o left function [%06o..%06o]; single-stepping instead\n",
                    target_pc, cur_fn->start_address, cur_fn->end_address);
                dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE, log_message);
                stepping_to_line = false;
                target_pc = 0;
            }
        }

        // Set a temporary breakpoint at the target address if we're stepping to a line
        if (stepping_to_line && target_pc != 0 && target_pc != current_pc)
        {
            snprintf(log_message, sizeof(log_message),
                     "Setting temporary breakpoint at address %06o\n", target_pc);
            dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE, log_message);

            // Use the CPU's breakpoint system to set a temporary breakpoint
            // This breakpoint will be automatically removed when hit
            bkpt_manager_add_ctx(target_pc, BP_TYPE_TEMPORARY, NULL, NULL, NULL, step_pil,
                                 step_pcr);
        }
        else
        {
            // Tell breakpoint manager to step one instruction
            bkpt_manager_step_one_ctx(step_pil, step_pcr);
        }

        ensure_cpu_running();
        return 0;
    }

    // Step in - intelligent source-level stepping (F11)
    if (step_type == STEP_IN)
    {
        snprintf(log_message, sizeof(log_message), "Step In from %06o\n", current_pc);
        dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE, log_message);

        // One instruction. A step in follows its source line (s_line_step, see line_step_continue): when the
        // instruction is a call (JPL) the program is then in the callee and the step ends there, and when the
        // line has a condition that skips its call the step ends on the next line. Looking ahead in the line for
        // a JPL and running to its target does neither: a call that the line skips is never reached.
        snprintf(log_message, sizeof(log_message), "Step In (instruction level) from %06o\n",
                 current_pc);
        dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE, log_message);

        bkpt_manager_step_one_ctx(step_pil, step_pcr);
        ensure_cpu_running();
        return 0;
    }

    // Step out - step to the return address (Shift+F11)
    if (step_type == STEP_OUT)
    {
        uint16_t return_addr = 0;

        // The routine this is in was called while the debugger followed the program: leave that call,
        // not an inner one of the same routine. L does not tell it: it holds the link of the last
        // call made, which may have come back already.
        CpuCall call;
        if (cpu_calls_innermost(step_pil, step_pcr, &call))
        {
            snprintf(log_message, sizeof(log_message),
                     "Stepping out of the call at %06o, to %06o or %06o\n", call.pc, call.link,
                     (uint16_t)(call.link + 1));
            dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE, log_message);
            arm_call_return(call.link, step_pil, step_pcr, call.number);
            ensure_cpu_running();
            return 0;
        }
        if (cpu_calls_none(step_pil))
        {
            return dap_server_refuse(server, "There is no call to step out of: the program is not "
                                             "inside a routine that was called with JPL");
        }
        // Calls may be open that were made before the debugger was there: what the registers and the
        // stack say, below.

        // Look up csav/cret addresses for special handling
        const symbol_entry_t *csav_sym = NULL;
        const symbol_entry_t *cret_sym = NULL;
        if (s_symbol_tables.symbol_table_aout)
        {
            csav_sym = symbols_lookup_by_name(s_symbol_tables.symbol_table_aout, "csav");
            cret_sym = symbols_lookup_by_name(s_symbol_tables.symbol_table_aout, "cret");
        }
        if (!csav_sym && s_symbol_tables.symbol_table_map)
        {
            csav_sym = symbols_lookup_by_name(s_symbol_tables.symbol_table_map, "csav");
        }
        if (!cret_sym && s_symbol_tables.symbol_table_map)
        {
            cret_sym = symbols_lookup_by_name(s_symbol_tables.symbol_table_map, "cret");
        }

        // Special case: inside csav (function prologue helper).
        // L points to .word NNN (frame size parameter). The function body
        // resumes at L+1. Using L directly would set a breakpoint on data
        // and crash, so we must skip past the .word.
        if (csav_sym && cret_sym && gPC >= csav_sym->address && gPC < cret_sym->address)
        {
            return_addr = gL + 1;
            snprintf(log_message, sizeof(log_message),
                     "Stepping out of csav to function body at %06o\n", return_addr);
            dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE, log_message);
            bkpt_manager_add_ctx(return_addr, BP_TYPE_TEMPORARY, NULL, NULL, NULL, step_pil,
                                 step_pcr);
            ensure_cpu_running();
            return 0;
        }

        // Special case: inside cret (function epilogue helper).
        // B still points to the current frame (not yet restored).
        // B[1] = return address to the function's caller.
        if (cret_sym && gPC >= cret_sym->address && gPC < cret_sym->address + 8)
        {
            return_addr = dbg_read_data(gB + 1);
            snprintf(log_message, sizeof(log_message), "Stepping out of cret to caller at %06o\n",
                     return_addr);
            dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE, log_message);
            bkpt_manager_add_ctx(return_addr, BP_TYPE_TEMPORARY, NULL, NULL, NULL, step_pil,
                                 step_pcr);
            ensure_cpu_running();
            return 0;
        }

        // Determine return address using both L register and B-chain,
        // picking the right one based on whether csav has executed.
        //
        // Before csav: L = return address (set by JPL), B = caller's frame
        // After csav:  L = garbage (.word addr), B = our frame, B[1] = return addr
        //
        // Strategy: if B[1] and L both look valid, we need to know which
        // is correct. We detect "after csav" by checking if B[1] points
        // into the calling function (the function that contains the address
        // L held at function entry). If B[1] looks like a return to our
        // direct caller and B[0] is a valid old-B, prefer B[1].
        // Otherwise, use L.
        {
            uint16_t b_ret = 0;
            uint16_t l_ret = gL;
            bool b_chain_valid = false;

            // Check B-chain
            if (s_symbol_tables.debug_info)
            {
                symbol_function_t *fn = symbols_find_function_at(s_symbol_tables.debug_info, gPC);
                if (fn && fn->start_address != gPC)
                {
                    // Trap-free debugger reads (see dbg_read_data); preserve the
                    // old "unmapped -> 0 -> skip" semantics so the heuristic below
                    // is unchanged (dbg_read_data returns -1 on a bad page).
                    int saved_ret_w = dbg_read_data(gB + 1);
                    int old_b_w = dbg_read_data(gB);
                    uint16_t saved_ret = (saved_ret_w < 0) ? 0 : (uint16_t)saved_ret_w;
                    uint16_t old_b = (old_b_w < 0) ? 0 : (uint16_t)old_b_w;
                    // B-chain is valid if: B[0] != B (frame pointer changed),
                    // B[0] > B (old frame is higher in stack), and B[1]
                    // points to a different function than we're in now.
                    if (saved_ret > 0 && old_b > 0 && old_b != gB && old_b > gB)
                    {
                        // Verify B[1] doesn't point into our own function
                        // (which would mean csav hasn't run yet and B is
                        // still the caller's frame)
                        symbol_function_t *ret_fn =
                            symbols_find_function_at(s_symbol_tables.debug_info, saved_ret);
                        if (!ret_fn || ret_fn != fn)
                        {
                            b_ret = saved_ret;
                            b_chain_valid = true;
                        }
                    }
                }
            }

            // If B-chain is valid AND L looks like it points into our
            // own function (meaning csav overwrote it), use B-chain.
            // Otherwise prefer L (still contains the return address).
            if (b_chain_valid)
            {
                symbol_function_t *l_fn =
                    s_symbol_tables.debug_info
                        ? symbols_find_function_at(s_symbol_tables.debug_info, l_ret)
                        : NULL;
                symbol_function_t *cur_fn =
                    s_symbol_tables.debug_info
                        ? symbols_find_function_at(s_symbol_tables.debug_info, gPC)
                        : NULL;

                if (l_fn && l_fn == cur_fn)
                {
                    // L points into our own function - csav overwrote it.
                    // Use B-chain.
                    return_addr = b_ret;
                }
                else
                {
                    // L points elsewhere - it's still the return address.
                    // This means csav hasn't run yet despite being past
                    // fn->start_address (pre-csav prologue instructions).
                    return_addr = l_ret;
                }
            }

            if (return_addr == 0)
            {
                return_addr = l_ret;
            }
        }

        if (return_addr != 0)
        {
            // The routine comes back at the return address or one word after it (a skip
            // return, the normal return of a PLANC routine): see arm_call_return.
            snprintf(log_message, sizeof(log_message), "Stepping out to %06o or %06o\n",
                     return_addr, (uint16_t)(return_addr + 1));
            dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE, log_message);
            arm_call_return(return_addr, step_pil, step_pcr, cpu_calls_next_number());
            ensure_cpu_running();
            return 0;
        }
        return dap_server_refuse(server,
                                 "There is no call to step out of: L holds no return address");
    }

    return -1;
}

/********************************** HELPER FUNCTIONS **********************************/

/// @brief Check if a string ends with a specific suffix
/// @param str The string to check
/// @param suffix The suffix to look for
/// @return true if str ends with suffix, false otherwise
static bool str_ends_with(const char *str, const char *suffix)
{
    if (!str || !suffix)
    {
        return false;
    }

    size_t str_len = strlen(str);
    size_t suffix_len = strlen(suffix);

    if (suffix_len > str_len)
    {
        return false;
    }

    return strcmp(str + str_len - suffix_len, suffix) == 0;
}

/// @brief Free all source references
static void free_source_references(void)
{
    for (int i = 0; i < source_ref_count; i++)
    {
        if (source_refs[i].filepath)
        {
            free(source_refs[i].filepath);
        }
        if (source_refs[i].content)
        {
            free(source_refs[i].content);
        }
    }
    if (source_refs)
    {
        free(source_refs);
    }
    source_refs = NULL;
    source_ref_count = 0;
}

/********************************** CALLBACKS **********************************/

/**
 * @brief Step Next command handler
 *
 * Handles the 'next' command by stepping over the current line/statement
 * VS Code F10
 *
 * @param server The DAP server instance
 * @return int 0 on success, non-zero on failure
 */
static int cmd_next(DAPServer *server)
{
    if (dump_refuses(server))
    {
        return -1;
    }
    return debugger_step_cpu(server, STEP_OVER);
}

/**
 * @brief Step In command handler
 *
 * Handles the 'stepIn' command by stepping into a function call
 * VS Code F11
 *
 * @param server The DAP server instance
 * @return int 0 on success, non-zero on failure
 */
static int cmd_step_in(DAPServer *server)
{
    if (dump_refuses(server))
    {
        return -1;
    }
    return debugger_step_cpu(server, STEP_IN);
}

/**
 * @brief Step Out command handler
 *
 * Handles the 'stepOut' command by stepping out of the current function
 * VS Code Shift+F11
 * @param server The DAP server instance
 * @return int 0 on success, non-zero on failure
 */
static int cmd_step_out(DAPServer *server)
{
    if (dump_refuses(server))
    {
        return -1;
    }
    return debugger_step_cpu(server, STEP_OUT);
}

static int cmd_continue(DAPServer *server)
{
    if (dump_refuses(server))
    {
        return -1;
    }
    (void)server;

    CPURunMode run_mode = cpu_get_run_mode();
    if ((run_mode == CPU_PAUSED) || (run_mode == CPU_BREAKPOINT))
    {
        s_start_held = false; // the client starts the program itself, without configurationDone
        cpu_set_run_mode(CPU_RUNNING);
        return 0;
    }
    if (nothing_to_start())
    {
        return dap_server_refuse(server, "No program is loaded that can run");
    }
    if (run_mode == CPU_STOPPED)
    {
        cpu_set_run_mode(CPU_RUNNING); // the shell sees it at its prompt and runs the program
        return 0;
    }

    return 1; // it runs already
}

/**
 * @brief Handle DAP scopes request
 *
 * This function creates scope objects for the variables visible in the current stack frame.
 * It defines several scopes:
 * 1. Locals - Local variables
 * 2. CPU Registers - CPU register values
 * 3. Memory - Memory regions
 *
 * @param server The DAP server instance
 * @return int 0 on success, non-zero on failure
 */
// Last frame_id requested by scopes - used by add_local_variables
// to show the correct function's variables, not always the top frame.
static int scopes_active_frame_id = 0;

static int cmd_scopes(DAPServer *server)
{
    if (!server)
    {
        return -1;
    }

    // Extract frame_id from the command context
    int frame_id = server->current_command.context.scopes.frame_id;
    scopes_active_frame_id = frame_id;
    s_view_count = 0; // the typed values of the stop before are gone (add_typed_variable)

    // Allocate memory for the scopes
    DAPScope *scopes = (DAPScope *)calloc(NUM_SCOPES, sizeof(DAPScope));
    if (!scopes)
    {
        dap_server_send_output_category(server, DAP_OUTPUT_STDERR,
                                        "Error: Failed to allocate memory for scopes\n");
        return -1;
    }

    // Set up Locals scope
    int scope_index = 0;

    // Show Locals scope if we have C debug info for the requested frame's PC
    {
        bool has_c_locals = false;
        int c_var_count = 0;

        // Use the requested frame's PC, not gPC (which is always the top frame)
        uint16_t frame_pc = gPC;
        if (frame_id >= 0 && frame_id < s_stack_trace.frame_count)
        {
            frame_pc = stack_frame_pc(frame_id);
        }

        if (s_symbol_tables.debug_info)
        {
            symbol_function_t *func =
                symbols_find_function_at(s_symbol_tables.debug_info, frame_pc);
            if (func && func->variable_count > 0)
            {
                has_c_locals = true;
                c_var_count = func->variable_count;
            }
        }

        if (has_c_locals ||
            s_stack_trace.frames[s_stack_trace.current_frame].variables.number_of_variables > 0)
        {
            int named_vars = has_c_locals ? c_var_count
                                          : s_stack_trace.frames[s_stack_trace.current_frame]
                                                .variables.number_of_variables;

            scopes[scope_index].name = strdup("Locals");
            scopes[scope_index].variables_reference = SCOPE_ID_LOCALS;
            scopes[scope_index].named_variables = named_vars;
            scopes[scope_index].indexed_variables = 0;
            scopes[scope_index].expensive = false;
            scopes[scope_index].source_path = NULL;
            scopes[scope_index].line = 0;
            scopes[scope_index].column = 0;
            scopes[scope_index].end_line = 0;
            scopes[scope_index].end_column = 0;
            scope_index++;
        }
    }

    // Globals: the variables at a fixed address that the .srcmap names (GLOBAL lines)
    if (s_symbol_tables.debug_info && s_symbol_tables.debug_info->global_count > 0)
    {
        scopes[scope_index].name = strdup("Globals");
        scopes[scope_index].variables_reference = SCOPE_ID_GLOBALS;
        scopes[scope_index].named_variables = s_symbol_tables.debug_info->global_count;
        scopes[scope_index].indexed_variables = 0;
        scopes[scope_index].expensive = false;
        scopes[scope_index].source_path = NULL;
        scopes[scope_index].line = 0;
        scopes[scope_index].column = 0;
        scopes[scope_index].end_line = 0;
        scopes[scope_index].end_column = 0;
        scope_index++;
    }

    // Set up CPU Registers scope
    scopes[scope_index].name = strdup("CPU Registers");
    scopes[scope_index].variables_reference = SCOPE_ID_REGISTERS;
    scopes[scope_index].named_variables = 9; // STS, D, P, B, L, A, T, X + EA
    scopes[scope_index].indexed_variables = 0;
    scopes[scope_index].expensive = false;
    // Source location fields are optional, set to 0/NULL
    scopes[scope_index].source_path = NULL;
    scopes[scope_index].line = 0;
    scopes[scope_index].column = 0;
    scopes[scope_index].end_line = 0;
    scopes[scope_index].end_column = 0;

    // Set up Levels registers
    scope_index++;
    scopes[scope_index].name = strdup("Interrupt levels");
    scopes[scope_index].variables_reference = SCOPE_ID_LEVELS;
    scopes[scope_index].named_variables = 0; // 16 levels + PIL/PVL
    scopes[scope_index].indexed_variables = 0;
    scopes[scope_index].expensive = false;
    // Source location fields are optional, set to 0/NULL
    scopes[scope_index].source_path = NULL;
    scopes[scope_index].line = 0;
    scopes[scope_index].column = 0;
    scopes[scope_index].end_line = 0;
    scopes[scope_index].end_column = 0;

    // Set up Internal Registers - Read scope
    scope_index++;
    scopes[scope_index].name = strdup("Internal Registers - Read");
    scopes[scope_index].variables_reference = SCOPE_ID_INTERNAL_REGISTERS_READ;
    scopes[scope_index].named_variables = 1; // 13 internal register
    scopes[scope_index].indexed_variables = 0;
    // Source location fields are optional, set to 0/NULL
    scopes[scope_index].source_path = NULL;
    scopes[scope_index].line = 0;
    scopes[scope_index].column = 0;
    scopes[scope_index].end_line = 0;
    scopes[scope_index].end_column = 0;

    // Set up Internal Registers - Write scope
    scope_index++;
    scopes[scope_index].name = strdup("Internal Registers - Write");
    scopes[scope_index].variables_reference = SCOPE_ID_INTERNAL_REGISTERS_WRITE;
    scopes[scope_index].named_variables = 10; // num internal registers
    scopes[scope_index].indexed_variables = 0;
    // Source location fields are optional, set to 0/NULL
    scopes[scope_index].source_path = NULL;
    scopes[scope_index].line = 0;
    scopes[scope_index].column = 0;
    scopes[scope_index].end_line = 0;
    scopes[scope_index].end_column = 0;

    // Set up Memory scope
    scope_index++;
    scopes[scope_index].name = strdup("MMS");
    scopes[scope_index].variables_reference = SCOPE_ID_MEM_MMS;
    scopes[scope_index].named_variables = 3; // Number of memory regions
    scopes[scope_index].indexed_variables = 0;
    scopes[scope_index].expensive = true; // Memory access is expensive
    // Source location fields are optional, set to 0/NULL
    scopes[scope_index].source_path = NULL;
    scopes[scope_index].line = 0;
    scopes[scope_index].column = 0;
    scopes[scope_index].end_line = 0;
    scopes[scope_index].end_column = 0;

    // Store the scopes in the command context for the DAP server to use
    server->current_command.context.scopes.scopes = scopes;
    server->current_command.context.scopes.scope_count = NUM_SCOPES;

    return 0;
}

/**
 * @brief Helper function to add a variable to the server's variable array
 *
 * @param server The DAP server instance
 * @param name Variable name
 * @param value Variable value
 * @param type Variable type
 * @param variables_reference Reference for child variables (0 for leaf variables)
 * @param memory_reference Optional memory reference
 * @param kind Enum of variable kind (property, method, etc.)
 * @param attributes Enum of attributes
 * @return DAPVariable* Pointer to the newly added variable or NULL on failure
 */
static DAPVariable *add_variable_to_array(DAPServer *server, const char *name, const char *value,
                                          const char *type, uint32_t memory_reference,

                                          int variables_reference, DAPVariableKind kind,
                                          DAPVariableAttributes attributes)
{
    if (!server || !name || !value)
    {
        return NULL;
    }

    // Increase the count and reallocate the array
    server->current_command.context.variables.variable_count++;
    server->current_command.context.variables.variable_array =
        realloc(server->current_command.context.variables.variable_array,
                server->current_command.context.variables.variable_count * sizeof(DAPVariable));

    if (!server->current_command.context.variables.variable_array)
    {
        server->current_command.context.variables.variable_count--;
        return NULL;
    }

    // Get a pointer to the newly added variable
    DAPVariable *var =
        &server->current_command.context.variables
             .variable_array[server->current_command.context.variables.variable_count - 1];

    // Initialize the variable with the provided values
    var->name = name ? strdup(name) : NULL;
    var->value = value ? strdup(value) : NULL;
    var->type = type ? strdup(type) : NULL;
    var->memory_reference = memory_reference;
    var->variables_reference = variables_reference;
    var->named_variables = 0;
    var->indexed_variables = 0;
    var->evaluate_name = NULL;

    var->presentation_hint.kind = kind;
    var->presentation_hint.attributes = attributes;
    var->presentation_hint.visibility = DAP_VARIABLE_VISIBILITY_NONE;

    return var;
}

/*
 * Typed values: the type text of a GLOBAL or LOCAL line of the .srcmap (planc -g of nd-lang,
 * its docs/debug-types.md) read against memory. The grammar:
 *
 *     word | byte | N bytes          a simple value of 2, 1 or N bytes
 *     bits(FIRST:WIDTH)              WIDTH bits of the word, the lowest one bit FIRST (bit 0
 *                                    is the bottom bit); only inside a record
 *     {SIZE;NAME@OFF:TYPE,...}       a record of SIZE bytes, each component OFF bytes in
 *     TYPE(LO:HI)                    an array of TYPE, lowest index LO first. TYPE can be an
 *                                    array itself: "word(0:3)(0:2)" is m(0:2,0:3), the last
 *                                    group the first dimension, rows one behind the other
 *     TYPE(LO:HI)+N                  the same, the first element N bytes into the first word
 *                                    (BYTES with an odd lowest index: +1)
 *     bit(LO:HI)+F                   a row of bits (BOOLEAN ARRAY PACKED): element i is bit
 *                                    F + (i - LO) counted from the top bit of the first byte
 *     desc TYPE                      three words: the WORD address index 0 would have, the
 *                                    lowest and the highest index; the elements are TYPE
 *     ptr TYPE(LO:HI)                one word: the WORD address index 0 would have
 *     ref TYPE                       one word: the WORD address of a TYPE
 *     at TYPE                        a pointer: one word, the WORD address of a TYPE, NIL 0
 *     at ^K                          a pointer to the record whose component it is (K = 1),
 *                                    or to the record K - 1 records further out
 *
 * Places are byte addresses here (word address * 2), because elements and components can
 * start in either byte of a word; the first byte of a word is its high byte. An element of a
 * row of bits has a BIT address (byte address * 8 + bit, bit 0 the top bit).
 */
typedef struct
{
    const char *p; /* the text, not ended by a NUL: len characters */
    size_t len;
} dbg_text;

/* What a view opens to */
typedef enum
{
    VIEW_RECORD, /* the components of a record */
    VIEW_ARRAY,  /* the elements of an array */
    VIEW_BITS,   /* the elements of a row of bits */
    VIEW_TARGET  /* what a pointer points at: one child, IND */
} dbg_view_kind;

/* An expandable value: an array (its elements), a record (its components), a pointer */
typedef struct
{
    dbg_text type;      /* array: the type of an element; record: the record's type; pointer:
                           the type of what it points at */
    dbg_view_kind kind;
    long lo;            /* array: the indexes listed */
    long hi;
    uint32_t base;      /* array: the byte address index 0 has (bits: the bit address);
                           record, pointer: the byte address of the value */
    int parent;         /* the record view this value is a component of (an element: the
                           one its array is in); -1 none. "at ^K" is found through it */
} dbg_view;

static dbg_view s_views[SCOPE_ID_VIEW_MAX];


static bool text_is(dbg_text t, const char *s)
{
    size_t n = strlen(s);
    return t.len == n && memcmp(t.p, s, n) == 0;
}

static bool text_starts(dbg_text t, const char *s)
{
    size_t n = strlen(s);
    return t.len >= n && memcmp(t.p, s, n) == 0;
}

/* A number from text t at *i, with an optional minus sign; false if there is none */
static bool text_number(dbg_text t, size_t *i, long *v)
{
    bool neg = false;
    long n = 0;
    size_t start;
    if (*i < t.len && t.p[*i] == '-')
    {
        neg = true;
        (*i)++;
    }
    start = *i;
    while (*i < t.len && t.p[*i] >= '0' && t.p[*i] <= '9')
    {
        n = (n * 10) + (t.p[*i] - '0');
        (*i)++;
    }
    *v = neg ? -n : n;
    return *i > start;
}

/*
 * An array type "ELEM(LO:HI)" or "ELEM(LO:HI)+N": the element's type, the bounds and the
 * unused bytes (bits for "bit") in front of the first element. False for every other type.
 */
static bool text_array(dbg_text t, dbg_text *elem, long *lo, long *hi, long *pad)
{
    size_t end = t.len;
    size_t i;
    int depth = 0;
    *pad = 0;
    i = end;
    while (i > 0 && t.p[i - 1] >= '0' && t.p[i - 1] <= '9')
    {
        i--;
    }
    if (i < end && i >= 2 && t.p[i - 1] == '+' && t.p[i - 2] == ')')
    {
        size_t k = i;
        (void)text_number(t, &k, pad);
        end = i - 1;
    }
    if (end < 5 || t.p[end - 1] != ')')
    {
        return false;
    }
    /* the '(' that opens the last group, at depth 0 */
    for (i = end; i-- > 0;)
    {
        char c = t.p[i];
        if (c == ')' || c == '}')
        {
            depth++;
        }
        else if (c == '(' || c == '{')
        {
            depth--;
            if (depth == 0)
            {
                break;
            }
        }
    }
    if (i == (size_t)-1 || i == 0 || t.p[i] != '(' || text_starts(t, "bits("))
    {
        return false;
    }
    size_t k = i + 1;
    if (!text_number(t, &k, lo) || k >= end || t.p[k] != ':')
    {
        return false;
    }
    k++;
    if (!text_number(t, &k, hi) || k != end - 1 || *hi < *lo)
    {
        return false;
    }
    elem->p = t.p;
    elem->len = i;
    return true;
}

/* The bytes a value of type t takes; 0 if not known */
static long text_size(dbg_text t)
{
    dbg_text elem;
    long lo;
    long hi;
    long pad;
    size_t i = 0;
    long n;
    if (text_is(t, "word"))
    {
        return 2;
    }
    if (text_is(t, "byte"))
    {
        return 1;
    }
    if (t.len > 0 && t.p[0] == '{')
    {
        i = 1;
        return text_number(t, &i, &n) ? n : 0;
    }
    if (text_array(t, &elem, &lo, &hi, &pad))
    {
        long es = text_size(elem);
        return es ? pad + ((hi - lo + 1) * es) : 0;
    }
    if (text_starts(t, "at "))
    {
        return 2; /* a pointer; after the arrays: "at word(0:2)" is an array of pointers */
    }
    if (text_is(t, "real 6"))
    {
        return 6; /* the REAL of PLANC-100, three words */
    }
    if (text_number(t, &i, &n) && i < t.len && t.p[i] == ' ')
    {
        return n; /* "N bytes" */
    }
    return 0;
}

/*
 * The bytes from where an array whose element type is elem has index 0 to where the storage of
 * its element 0 starts: 0 for a simple element; for an element that is an array (a row of an
 * array of two dimensions) its lowest index times the bytes of its element, because a row lies
 * from its first element on. Needed where the address of index 0 is in memory (desc, ptr).
 */
static long text_row_shift(dbg_text elem)
{
    dbg_text inner;
    long lo;
    long hi;
    long pad;
    if (!text_array(elem, &inner, &lo, &hi, &pad) || text_is(inner, "bit"))
    {
        return 0;
    }
    return (lo * text_size(inner)) + text_row_shift(inner);
}

/* The word that holds byte address ba, read as the program sees it; -1 if it cannot be read */
static int view_word(uint32_t ba)
{
    return dbg_read_data((uint16_t)((ba >> 1) & 0xFFFFu));
}

/* The byte at byte address ba (the high byte of a word first); -1 if it cannot be read */
static int view_byte(uint32_t ba)
{
    int w = view_word(ba);
    if (w == -1)
    {
        return -1;
    }
    return (ba & 1u) ? (w & 0xFF) : ((w >> 8) & 0xFF);
}

/* A new expandable value; 0 when the table is full */
static int view_add(dbg_text type, dbg_view_kind kind, long lo, long hi, uint32_t base, int parent)
{
    if (s_view_count >= SCOPE_ID_VIEW_MAX)
    {
        return 0;
    }
    dbg_view *v = &s_views[s_view_count];
    v->type = type;
    v->kind = kind;
    v->lo = lo;
    v->hi = hi;
    v->base = base;
    v->parent = parent;
    return SCOPE_ID_VIEW_BASE + s_view_count++;
}

/* The reference an array of element type elem opens by, index 0 at byte address base: a row of
 * bits by bit address (base is then the bit address of index 0) */
static int view_add_array(dbg_text elem, long lo, long hi, uint32_t base, int parent)
{
    if (text_is(elem, "bit"))
    {
        return view_add(elem, VIEW_BITS, lo, hi, base, parent);
    }
    return text_size(elem) > 0 ? view_add(elem, VIEW_ARRAY, lo, hi, base, parent) : 0;
}

/*
 * One variable `name` of type t at byte address ba (an element of a row of bits: bit address):
 * its value, and when it is an array, a record or a pointer a reference the client opens it by
 * (add_view_children). ctx: the record view it is a component of, -1 none.
 */
/*
 * The text of a simple value of type text t at byte address ba: a byte, a word, or a REAL
 * ("real 6", the 48-bit float of float.c shown as the exact decimal of its bits by
 * float48_text: no host float on the way; digits past the first 40 are cut and "..." marks
 * that). The Variables view (add_typed_variable) and logpoints (log_lookup) both use it, so
 * they show the same text. A byte at an odd byte address is read as a byte only when t says
 * "byte"; any other t at an odd address is the word there.
 */
static void scalar_value_text(dbg_text t, uint32_t ba, char *out, size_t cap)
{
    if (text_is(t, "byte"))
    {
        int b = view_byte(ba);
        if (b == -1)
        {
            snprintf(out, cap, "<unreadable>");
        }
        else if (b >= 32 && b < 127)
        {
            char n[24];
            num_text(n, sizeof n, (uint32_t)b, 8, false);
            snprintf(out, cap, "%s '%c'", n, b);
        }
        else
        {
            num_text(out, cap, (uint32_t)b, 8, false);
        }
        return;
    }
    if (text_is(t, "real 6"))
    {
        int w0 = view_word(ba);
        int w1 = view_word(ba + 2u);
        int w2 = view_word(ba + 4u);
        if (w0 == -1 || w1 == -1 || w2 == -1)
        {
            snprintf(out, cap, "<unreadable>");
        }
        else
        {
            char num[72];
            float48_text((uint16_t)w0, (uint16_t)w1, (uint16_t)w2, num, sizeof num);
            snprintf(out, cap, "%s", num);
        }
        return;
    }
    int w = view_word(ba);
    if (w == -1)
    {
        snprintf(out, cap, "<unreadable>");
    }
    else
    {
        num_text(out, cap, (uint32_t)w, 16, true);
    }
}

static void add_typed_variable(DAPServer *server, const char *name, dbg_text t, uint32_t ba,
                               DAPVariableKind kind, int ctx)
{
    char value_str[160];
    char type_str[160];
    dbg_text elem;
    long lo;
    long hi;
    long pad;
    int ref = 0;
    int w;
    uint32_t mem = (ba >> 1) & 0xFFFFu;

    snprintf(type_str, sizeof(type_str), "%.*s", (int)(t.len < 159 ? t.len : 159), t.p);
    if (text_is(t, "bit"))
    {
        /* ba is a bit address: byte ba / 8, bit ba % 8 counted from the top */
        int b = view_byte(ba >> 3);
        mem = (ba >> 4) & 0xFFFFu;
        if (b == -1)
        {
            snprintf(value_str, sizeof(value_str), "<unreadable>");
        }
        else
        {
            int v = (b >> (7 - (int)(ba & 7u))) & 1;
            snprintf(value_str, sizeof(value_str), "%d (%s)", v, v ? "TRUE" : "FALSE");
        }
    }
    else if (text_starts(t, "desc "))
    {
        /* the descriptor: address for index 0, lowest, highest index */
        dbg_text et = { t.p + 5, t.len - 5 };
        int a0 = view_word(ba);
        int l = view_word(ba + 2);
        int h = view_word(ba + 4);
        if (a0 == -1 || l == -1 || h == -1)
        {
            snprintf(value_str, sizeof(value_str), "<unreadable>");
        }
        else
        {
            char at[24];
            num_text(at, sizeof at, (uint32_t)a0, 16, false);
            snprintf(value_str, sizeof(value_str), "(%d:%d) at %s", (int16_t)l, (int16_t)h, at);
            if (text_is(et, "bit"))
            {
                /* "desc bit", a BOOLEAN ARRAY PACKED parameter: element i is bit i counted
                 * from the top bit of the word at a0 (word i / 16, bit i % 16), so the bit
                 * address of index 0 is a0 * 16. Measured on the real PLANC-100 F (nd-lang
                 * probes DBK1, DBP1: the callee takes the word by SAD ZIN SHR 4 and the bit by
                 * SHD ZIN SHR 14; the caller passes the word of index 0 of fb(1:20), lowest 1).
                 * A negative lowest index was not measured: not opened. */
                if ((int16_t)l >= 0 && (int16_t)h >= (int16_t)l)
                {
                    ref = view_add_array(et, (int16_t)l, (int16_t)h, (uint32_t)a0 * 16u, ctx);
                }
            }
            else if ((int16_t)h >= (int16_t)l)
            {
                ref = view_add_array(et, (int16_t)l, (int16_t)h,
                                     (uint32_t)((long)a0 * 2 + text_row_shift(et)), ctx);
            }
        }
    }
    else if (text_starts(t, "ptr "))
    {
        dbg_text at = { t.p + 4, t.len - 4 };
        int a0 = view_word(ba);
        if (a0 == -1 || !text_array(at, &elem, &lo, &hi, &pad) || text_size(elem) == 0)
        {
            snprintf(value_str, sizeof(value_str), "<unreadable>");
        }
        else
        {
            char addr[24];
            num_text(addr, sizeof addr, (uint32_t)a0, 16, false);
            snprintf(value_str, sizeof(value_str), "(%ld:%ld) at %s", lo, hi, addr);
            ref = view_add_array(elem, lo, hi, (uint32_t)((long)a0 * 2 + text_row_shift(elem)),
                                 ctx);
        }
    }
    else if (text_starts(t, "ref "))
    {
        dbg_text rt = { t.p + 4, t.len - 4 };
        int a = view_word(ba);
        if (a == -1)
        {
            snprintf(value_str, sizeof(value_str), "<unreadable>");
        }
        else
        {
            add_typed_variable(server, name, rt, (uint32_t)a * 2u, kind, ctx);
            return;
        }
    }
    else if (text_array(t, &elem, &lo, &hi, &pad))
    {
        char at[24];
        num_text(at, sizeof at, mem, 16, false);
        snprintf(value_str, sizeof(value_str), "(%ld:%ld) at %s", lo, hi, at);
        if (text_is(elem, "bit"))
        {
            /* the bit address index 0 would have */
            ref = view_add_array(elem, lo, hi, (uint32_t)(((long)ba * 8) + pad - lo), ctx);
        }
        else
        {
            /* the byte address index 0 would have */
            ref = view_add_array(elem, lo, hi, (uint32_t)((long)ba + pad - (lo * text_size(elem))),
                                 ctx);
        }
    }
    else if (text_starts(t, "at "))
    {
        /* a pointer: what it points at opens as IND. After the arrays: "at word(0:2)" is an
         * array of pointers, a pointer to an array has no such text */
        dbg_text pt = { t.p + 3, t.len - 3 };
        int pctx = ctx;
        bool known = true;
        int a = view_word(ba);
        if (pt.len > 1 && pt.p[0] == '^')
        {
            /* the record K - 1 records out from the one it is a component of */
            size_t i = 1;
            long k = 0;
            int r = ctx;
            if (!text_number(pt, &i, &k) || i != pt.len || k < 1)
            {
                known = false;
            }
            for (; known && k > 1 && r >= 0; k--)
            {
                r = s_views[r].parent;
            }
            if (!known || r < 0 || s_views[r].kind != VIEW_RECORD)
            {
                known = false;
            }
            else
            {
                pt = s_views[r].type;
                pctx = s_views[r].parent;
                snprintf(type_str, sizeof(type_str), "at %.*s",
                         (int)(pt.len < 150 ? pt.len : 150), pt.p);
            }
        }
        if (a == -1)
        {
            snprintf(value_str, sizeof(value_str), "<unreadable>");
        }
        else if (a == 0)
        {
            snprintf(value_str, sizeof(value_str), "NIL");
        }
        else
        {
            num_text(value_str, sizeof(value_str), (uint32_t)a, 16, false);
            if (known)
            {
                ref = view_add(pt, VIEW_TARGET, 0, 0, (uint32_t)a * 2u, pctx);
            }
        }
    }
    else if (t.len > 0 && t.p[0] == '{')
    {
        char at[24];
        num_text(at, sizeof at, mem, 16, false);
        snprintf(value_str, sizeof(value_str), "record at %s", at);
        ref = view_add(t, VIEW_RECORD, 0, 0, ba, ctx);
    }
    else if (text_starts(t, "bits("))
    {
        size_t i = 5;
        long first;
        long width;
        w = view_word(ba);
        if (!text_number(t, &i, &first) || i >= t.len || t.p[i++] != ':' ||
            !text_number(t, &i, &width) || width < 1 || first < 0 || first + width > 16)
        {
            snprintf(value_str, sizeof(value_str), "<bad type>");
        }
        else if (w == -1)
        {
            snprintf(value_str, sizeof(value_str), "<unreadable>");
        }
        else
        {
            unsigned v = ((unsigned)w >> first) & ((1u << width) - 1u);
            num_text(value_str, sizeof(value_str), v, (int)width, false);
        }
    }
    else if (text_is(t, "byte") || text_is(t, "real 6") || text_is(t, "word") || (ba & 1u) != 0)
    {
        scalar_value_text(t, ba, value_str, sizeof(value_str));
    }
    else
    {
        /* N bytes: the words, in the radix */
        long n = text_size(t);
        size_t len = 0;
        value_str[0] = '\0';
        for (long k = 0; k < n && k < 32 && len + 10 < sizeof(value_str); k += 2)
        {
            char wt[24];
            w = view_word(ba + (uint32_t)k);
            num_text(wt, sizeof wt, w == -1 ? 0u : (uint32_t)(uint16_t)w, 16, false);
            len += (size_t)snprintf(value_str + len, sizeof(value_str) - len, "%s%s",
                                    k ? " " : "", wt);
        }
    }
    add_variable_to_array(server, name, value_str, type_str, mem, ref, kind,
                          DAP_VARIABLE_ATTR_NONE);
}

/* The value of {NAME} in a log message: a Local of the routine of the PC (read at B + its
 * offset, as add_local_variables does) or a Global of the source map, when its type is a
 * simple value (scalar_value_text: word, byte, REAL); else a register (expr_eval_condition's
 * names are not used: the text is the value, not a truth). 0 when there is none. */
static int log_lookup(const char *name, size_t n, char *out, size_t cap)
{
    symbol_debug_info_t *info = s_symbol_tables.debug_info;
    if (info)
    {
        symbol_function_t *func = symbols_find_function_at(info, gPC);
        if (func)
        {
            int var_count = 0;
            symbol_variable_t *vars = symbols_get_variables(func, &var_count);
            for (int i = 0; i < var_count; i++)
            {
                const char *ty = vars[i].type_name ? vars[i].type_name : "word";
                dbg_text t = { ty, strlen(ty) };
                if (strlen(vars[i].name) == n && strncasecmp(vars[i].name, name, n) == 0 &&
                    (text_is(t, "word") || text_is(t, "byte") || text_is(t, "real 6")))
                {
                    uint16_t addr = (uint16_t)((int16_t)gB + vars[i].offset);
                    scalar_value_text(t, (uint32_t)addr * 2u, out, cap);
                    return 1;
                }
            }
        }
        for (int i = 0; i < info->global_count; i++)
        {
            const symbol_global_t *g = &info->globals[i];
            const char *ty = g->type_name ? g->type_name : "word";
            dbg_text t = { ty, strlen(ty) };
            if (strlen(g->name) == n && strncasecmp(g->name, name, n) == 0)
            {
                if (text_is(t, "byte"))
                {
                    /* as add_global_variables: which half of its word holds it is not in
                     * the map, so the whole word */
                    int word = dbg_read_data(g->address);
                    char wt[24];
                    num_text(wt, sizeof wt, (uint32_t)(uint16_t)word, 16, false);
                    snprintf(out, cap, word == -1 ? "<unreadable>" : "word %s", wt);
                    return 1;
                }
                if (text_is(t, "word") || text_is(t, "real 6"))
                {
                    scalar_value_text(t, (uint32_t)g->address * 2u, out, cap);
                    return 1;
                }
            }
        }
    }
    return 0;
}

/* bkpt_log_hook: the message with each {NAME} replaced by its value (an unknown name stays
 * as written), one line, queued for the client. Runs on the CPU thread. */
static void dbg_log_hook(const char *text)
{
    pthread_mutex_lock(&s_log_lock);
    log_second_locked();
    const bool show = s_log_lines < LOG_LINES_A_SECOND;
    if (show)
    {
        s_log_lines++;
    }
    else
    {
        s_log_left_out++;
    }
    pthread_mutex_unlock(&s_log_lock);
    if (!show)
    {
        return;
    }

    char line[512];
    size_t o = 0;
    for (const char *p = text; *p && o + 1 < sizeof line; p++)
    {
        const char *close = (*p == '{') ? strchr(p, '}') : NULL;
        char val[96];
        if (close && log_lookup(p + 1, (size_t)(close - p - 1), val, sizeof val))
        {
            size_t k = strlen(val);
            if (o + k >= sizeof line - 1)
            {
                k = sizeof line - 2 - o;
            }
            memcpy(line + o, val, k);
            o += k;
            p = close;
        }
        else
        {
            line[o++] = *p;
        }
    }
    line[o++] = '\n';
    line[o] = '\0';
    pthread_mutex_lock(&s_log_lock);
    if (!log_put_locked(line, o))
    {
        s_log_left_out++;
    }
    pthread_mutex_unlock(&s_log_lock);
}

/* The elements of an array view, the components of a record view, or what a pointer points at */
static void add_view_children(DAPServer *server, int vi)
{
    char name[48];
    if (vi < 0 || vi >= s_view_count)
    {
        return;
    }
    const dbg_view v = s_views[vi];
    if (v.kind == VIEW_TARGET)
    {
        add_typed_variable(server, "IND", v.type, v.base, DAP_VARIABLE_KIND_DATA, v.parent);
        return;
    }
    if (v.kind == VIEW_ARRAY || v.kind == VIEW_BITS)
    {
        long es = v.kind == VIEW_BITS ? 1 : text_size(v.type);
        /* a byte address has 17 bits, a bit address 20 */
        uint32_t mask = v.kind == VIEW_BITS ? 0xFFFFFu : 0x1FFFFu;
        long last = v.hi;
        if (last - v.lo + 1 > VIEW_ARRAY_MAX_ELEMENTS)
        {
            last = v.lo + VIEW_ARRAY_MAX_ELEMENTS - 1;
        }
        for (long k = v.lo; k <= last; k++)
        {
            snprintf(name, sizeof(name), "[%ld]", k);
            add_typed_variable(server, name, v.type, (uint32_t)((long)v.base + (k * es)) & mask,
                               DAP_VARIABLE_KIND_DATA, v.parent);
        }
        return;
    }
    /* {SIZE;NAME@OFF:TYPE,...}: the components, each type up to the ',' or '}' at depth 0 */
    dbg_text t = v.type;
    size_t i = 1;
    while (i < t.len && t.p[i] != ';')
    {
        i++;
    }
    i++;
    while (i < t.len && t.p[i] != '}')
    {
        size_t ns = i;
        while (i < t.len && t.p[i] != '@')
        {
            i++;
        }
        size_t ne = i++;
        long off;
        if (!text_number(t, &i, &off) || i >= t.len || t.p[i] != ':')
        {
            return;
        }
        size_t ts = ++i;
        int depth = 0;
        while (i < t.len && !(depth == 0 && (t.p[i] == ',' || t.p[i] == '}')))
        {
            if (t.p[i] == '{' || t.p[i] == '(')
            {
                depth++;
            }
            else if (t.p[i] == '}' || t.p[i] == ')')
            {
                depth--;
            }
            i++;
        }
        dbg_text ft = { t.p + ts, i - ts };
        snprintf(name, sizeof(name), "%.*s", (int)(ne - ns < 47 ? ne - ns : 47), t.p + ns);
        add_typed_variable(server, name, ft, v.base + (uint32_t)off, DAP_VARIABLE_KIND_PROPERTY,
                           vi);
        if (i < t.len && t.p[i] == ',')
        {
            i++;
        }
    }
}

/**
 * @brief Add local variables to the variables array
 *
 * @param server The DAP server instance
 * @param info_message Buffer to write info message
 * @param info_message_size Size of info message buffer
 */
static void add_local_variables(DAPServer *server, char *info_message, size_t info_message_size)
{
    char value_str[64];

    // Check if we have C debug info and are in a C function
    if (s_symbol_tables.debug_info)
    {
        // Use the frame's PC and B register, not the top frame's
        uint16_t frame_pc = gPC;
        uint16_t frame_b = gB;
        int fid = scopes_active_frame_id;
        if (fid >= 0 && fid < s_stack_trace.frame_count)
        {
            frame_pc = stack_frame_pc(fid);
            frame_b = s_stack_trace.frames[fid].b_reg;
        }

        symbol_function_t *func = symbols_find_function_at(s_symbol_tables.debug_info, frame_pc);

        if (func)
        {
            int var_count = 0;
            symbol_variable_t *vars = symbols_get_variables(func, &var_count);

            for (int i = 0; i < var_count; i++)
            {
                // Read value from memory relative to the frame's B register
                // Parameters: B + offset (positive offsets, e.g. B+2)
                // Locals: B + offset (negative offsets, e.g. B-1)
                uint16_t addr = (uint16_t)((int16_t)frame_b + vars[i].offset);
                if (vars[i].type_name && strcmp(vars[i].type_name, "word") != 0)
                {
                    // an array, record, descriptor, ...: its type says how to read it
                    // (add_typed_variable)
                    dbg_text t = { vars[i].type_name, strlen(vars[i].type_name) };
                    add_typed_variable(server, vars[i].name, t, (uint32_t)addr * 2u,
                                       vars[i].is_parameter ? DAP_VARIABLE_KIND_DATA
                                                            : DAP_VARIABLE_KIND_PROPERTY,
                                       -1);
                    continue;
                }
                // Trap-free read (see dbg_read_data); returns -1 on a bad frame
                // address, making the guard below live.
                int word = dbg_read_data(addr);

                if (word != -1)
                {
                    num_text(value_str, sizeof(value_str), (uint32_t)word, 16, true);
                }
                else
                {
                    snprintf(value_str, sizeof(value_str), "<unreadable>");
                }

                add_variable_to_array(server, vars[i].name, value_str,
                                      vars[i].type_name ? vars[i].type_name : "int", addr, 0,
                                      vars[i].is_parameter ? DAP_VARIABLE_KIND_DATA
                                                           : DAP_VARIABLE_KIND_PROPERTY,
                                      DAP_VARIABLE_ATTR_NONE);
            }

            snprintf(info_message, info_message_size, "Function: %s (%d variables)\n", func->name,
                     var_count);
            return;
        }
    }

    // Fallback: show any variables from the stack trace frame
    // (assembly-level local variables, if any were set)
    if (s_stack_trace.frames[s_stack_trace.current_frame].variables.number_of_variables > 0)
    {
        LocalVariables *lv = &s_stack_trace.frames[s_stack_trace.current_frame].variables;
        for (int i = 0; i < lv->number_of_variables; i++)
        {
            add_variable_to_array(server, lv->variables[i].name ? lv->variables[i].name : "?",
                                  lv->variables[i].value ? lv->variables[i].value : "0",
                                  lv->variables[i].type ? lv->variables[i].type : "integer", 0, 0,
                                  DAP_VARIABLE_KIND_PROPERTY, DAP_VARIABLE_ATTR_NONE);
        }
    }
}

/*
 * The variables at a fixed address (GLOBAL lines of the .srcmap), read as the program sees
 * them through dbg_read_data (the trap-free read add_local_variables uses). Arrays and
 * records open to their elements and components (add_typed_variable).
 */
static void add_global_variables(DAPServer *server, char *info_message, size_t info_message_size)
{
    symbol_debug_info_t *info = s_symbol_tables.debug_info;
    if (!info)
    {
        return;
    }
    for (int i = 0; i < info->global_count; i++)
    {
        const symbol_global_t *g = &info->globals[i];
        dbg_text t = { g->type_name ? g->type_name : "word",
                       strlen(g->type_name ? g->type_name : "word") };
        if (text_is(t, "byte"))
        {
            /* a byte by itself: which half of its word holds it is not in the map, so the
             * whole word */
            char value_str[32];
            int word = dbg_read_data(g->address);
            char wt[24];
            num_text(wt, sizeof wt, (uint32_t)(uint16_t)word, 16, false);
            snprintf(value_str, sizeof(value_str), word == -1 ? "<unreadable>" : "word %s", wt);
            add_variable_to_array(server, g->name, value_str, "byte", g->address, 0,
                                  DAP_VARIABLE_KIND_DATA, DAP_VARIABLE_ATTR_NONE);
            continue;
        }
        add_typed_variable(server, g->name, t, (uint32_t)g->address * 2u,
                           DAP_VARIABLE_KIND_DATA, -1);
    }
    snprintf(info_message, info_message_size, "Globals: %d variables\n", info->global_count);
}

static void add_level_variables(DAPServer *server, char *info_message, size_t info_message_size)
{
    (void)info_message;
    (void)info_message_size;

    char value_str[100];

    // ADD PIL
    num_text(value_str, sizeof(value_str), gPIL, 16, false);
    add_variable_to_array(server,
                          "PIL",     // name
                          value_str, // value
                          "integer", // type
                          0,         // variablesReference
                          0,         // memoryReference (no memory reference for locals)
                          DAP_VARIABLE_KIND_PROPERTY, // kind
                          DAP_VARIABLE_ATTR_NONE      // attributes
    );

    // ADD PVL
    num_text(value_str, sizeof(value_str), gPVL, 16, false);
    add_variable_to_array(server,
                          "PVL",     // name
                          value_str, // value
                          "integer", // type
                          0,         // variablesReference
                          0,         // memoryReference (no memory reference for locals)
                          DAP_VARIABLE_KIND_PROPERTY, // kind
                          DAP_VARIABLE_ATTR_NONE      // attributes
    );

    for (int i = 0; i < 16; i++)
    {
        uint16_t r_p = g_reg->reg[i][_P];
        uint16_t r_pcr = g_reg->reg_PCR[i];
        uint16_t pt = 0;
        uint16_t apt = 0;

        // decode PCR
        uint16_t ring = r_pcr & 0x03;
        if (r_pcr & (1 << 2))
        {
            // Sixteen page table mode
            pt = (r_pcr >> 11) & 0x0F;
            apt = (r_pcr >> 7) & 0x0F;
        }
        else
        {
            // Four page table mode
            pt = (r_pcr >> 9) & 0x03;
            apt = (r_pcr >> 7) & 0x03;
        }
        char pcr_str[100];
        char ps[24];
        num_text(ps, sizeof ps, (uint32_t)r_p, 16, false);
        snprintf(pcr_str, sizeof(pcr_str), "Ring[%d] PT[%d] APT[%d] P[%s]", ring, pt, apt, ps);

        char name[20];
        snprintf(name, sizeof(name), "Level %d", i);

        char memory_reference[100];
        snprintf(memory_reference, sizeof(memory_reference), "0x%04x", r_p);

        add_variable_to_array(
            server,
            name,                   // name
            pcr_str,                // value
            "integer",              // type
            r_p,                    // memoryReference
            SCOPE_ID_PIL_BASE + i,  // variablesReference -> expandable per-PIL bank
            DAP_VARIABLE_KIND_DATA, // kind
            DAP_VARIABLE_ATTR_NONE  // attributes
        );
    }
}

/// @brief Emit the full register bank for a single interrupt level (PIL).
/// Used by the per-PIL sub-scope so the user can inspect any level's
/// registers, not just the current one.
static void add_pil_register_variables(DAPServer *server, int pil)
{
    if (!server || pil < 0 || pil > 15)
    {
        return;
    }

    char value_str[32];
    static const struct
    {
        const char *name;
        int idx;
    } regs[] = {
        {"STS", _STS}, {"P", _P}, {"B", _B}, {"L", _L}, {"A", _A}, {"T", _T}, {"X", _X}, {"D", 1},
    };
    // Note: "D" lives at index 1 in reg[level][] (slot between STS and P).

    for (size_t r = 0; r < sizeof(regs) / sizeof(regs[0]); r++)
    {
        uint16_t v = g_reg->reg[pil][regs[r].idx];
        num_text(value_str, sizeof(value_str), v, 16, false);
        add_variable_to_array(server, regs[r].name, value_str, "integer", v, 0,
                              DAP_VARIABLE_KIND_DATA, DAP_VARIABLE_ATTR_NONE);
    }

    // Also include the per-level paging control register so callers can
    // verify ring/PT/APT/priority/PTM-readiness for that level.
    num_text(value_str, sizeof(value_str), g_reg->reg_PCR[pil], 16, false);
    add_variable_to_array(server, "PCR", value_str, "integer", 0, 0, DAP_VARIABLE_KIND_DATA,
                          DAP_VARIABLE_ATTR_NONE);
}

/**
 * @brief Add CPU register variables to the variables array
 *
 * @param server The DAP server instance
 * @param info_message Buffer to write info message
 * @param info_message_size Size of info message buffer
 */
static void add_register_variables(DAPServer *server, char *info_message, size_t info_message_size)
{
    snprintf(info_message, info_message_size, "Loading CPU registers\n");

    // Property kind with no attributes

    server->current_command.context.variables.variable_count = 0;

    // Register formatting
    char value_str[32];

    // Add the ST register (Status register)
    num_text(value_str, sizeof(value_str), gSTSr, 16, false);
    add_variable_to_array(server,
                          "STS",     // name
                          value_str, // value
                          //"bitmap",                  // type
                          "integer",
                          -1,                     // memoryReference  (-1 = not present)
                          SCOPE_ID_STATUS_FLAGS,  // variablesReference
                          DAP_VARIABLE_KIND_DATA, // kind
                          DAP_VARIABLE_ATTR_NONE  // attributes
    );

    // Add the D register (Data register)
    num_text(value_str, sizeof(value_str), gD, 16, false);
    add_variable_to_array(server,
                          "D",                    // name
                          value_str,              // value
                          "integer",              // type
                          gD,                     // memoryReference
                          0,                      // variablesReference
                          DAP_VARIABLE_KIND_DATA, // kind
                          DAP_VARIABLE_ATTR_NONE  // attributes
    );

    // Add the P register (Program Counter)
    num_text(value_str, sizeof(value_str), gPC, 16, false);
    add_variable_to_array(server,
                          "P",                    // name
                          value_str,              // value
                          "integer",              // type
                          gPC,                    // memoryReference
                          0,                      // variablesReference
                          DAP_VARIABLE_KIND_DATA, // kind
                          DAP_VARIABLE_ATTR_NONE  // attributes
    );

    // Add the B register (B register)
    num_text(value_str, sizeof(value_str), gB, 16, false);
    add_variable_to_array(server,
                          "B",                    // name
                          value_str,              // value
                          "integer",              // type
                          gB,                     // memoryReference
                          0,                      // variablesReference
                          DAP_VARIABLE_KIND_DATA, // kind
                          DAP_VARIABLE_ATTR_NONE  // attributes
    );

    // Add the L register (Link register)
    num_text(value_str, sizeof(value_str), gL, 16, false);
    add_variable_to_array(server,
                          "L",                    // name
                          value_str,              // value
                          "integer",              // type
                          gL,                     // memoryReference
                          0,                      // variablesReference
                          DAP_VARIABLE_KIND_DATA, // kind
                          DAP_VARIABLE_ATTR_NONE  // attributes
    );

    // Add the A register (Accumulator)
    num_text(value_str, sizeof(value_str), gA, 16, false);
    add_variable_to_array(server,
                          "A",                    // name
                          value_str,              // value
                          "integer",              // type
                          gA,                     // memoryReference
                          0,                      // variablesReference
                          DAP_VARIABLE_KIND_DATA, // kind
                          DAP_VARIABLE_ATTR_NONE  // attributes
    );

    // Add the T register (T register)
    num_text(value_str, sizeof(value_str), gT, 16, false);
    add_variable_to_array(server,
                          "T",                    // name
                          value_str,              // value
                          "integer",              // type
                          gT,                     // memoryReference
                          0,                      // variablesReference
                          DAP_VARIABLE_KIND_DATA, // kind
                          DAP_VARIABLE_ATTR_NONE  // attributes
    );

    // Add the X register (Index register)
    num_text(value_str, sizeof(value_str), gX, 16, false);
    add_variable_to_array(server,
                          "X",                    // name
                          value_str,              // value
                          "integer",              // type
                          gX,                     // memoryReference
                          0,                      // variablesReference
                          DAP_VARIABLE_KIND_DATA, // kind
                          DAP_VARIABLE_ATTR_NONE  // attributes
    );

    // Add the Effective address register
    num_text(value_str, sizeof(value_str), gEA, 16, false);
    add_variable_to_array(server,
                          "EA",                   // name
                          value_str,              // value
                          "integer",              // type
                          gEA,                    // memoryReference
                          0,                      // variablesReference
                          DAP_VARIABLE_KIND_DATA, // kind
                          DAP_VARIABLE_ATTR_NONE  // attributes
    );
}

/**
 * @brief Add internal CPU register variables to the variables array
 *
 * @param server The DAP server instance
 * @param info_message Buffer to write info message
 * @param info_message_size Size of info message buffer
 */
static void add_internal_registers_read_variables(DAPServer *server, char *info_message,
                                                  size_t info_message_size)
{
    snprintf(info_message, info_message_size, "Loading internal CPU registers\n");

    // Property kind with readonly attribute

    server->current_command.context.variables.variable_count = 0;

    // Register formatting
    char value_str[32];

    // Define the internal registers with their addresses
    struct
    {
        const char *name;
        uint16_t *reg_ptr;
        const char *type;
    } internal_regs[] = {
        {"PANS", &g_reg->reg_PANS, "octal"}, // Panel status
        {"OPR", &g_reg->reg_OPR, "octal"},   // Operator register
        {"PGS", &g_reg->reg_PGS, "octal"},   // Paging status register
        {"PVL", &g_reg->reg_PVL, "octal"},   // Page violation limit register
        {"IIC", &g_reg->reg_IIC, "octal"},   // Internal interrupt code register
        {"IID", &g_reg->reg_IID, "octal"},   // Internal interrupt detect register
        {"PID", &g_reg->reg_PID, "octal"},   // Priority interrupt detect register
        {"PIE", &g_reg->reg_PIE, "octal"},   // Priority interrupt enable register
        {"CSR", &g_reg->reg_CSR, "octal"},   // Control store register
        {"ALD", &g_reg->reg_ALD, "octal"},   // Auto-load descriptor register
        {"PES", &g_reg->reg_PES, "octal"},   // Page error status register
        {"PGC", &g_reg->reg_PGC, "octal"},   // Paging Control Register
        {"PEA", &g_reg->reg_PEA, "octal"},   // Page error address register
    };

    const int num_regs = sizeof(internal_regs) / sizeof(internal_regs[0]);

    // Add each internal register to the variable array
    for (int i = 0; i < num_regs; i++)
    {
        // Format the register value in octal
        num_text(value_str, sizeof(value_str), *(internal_regs[i].reg_ptr), 16, false);

        // Add the register to the variable array
        add_variable_to_array(server,
                              internal_regs[i].name, // name
                              value_str,             // value
                              internal_regs[i].type, // type
                              -1, // memoryReference - safely truncate to 32-bit if needed
                              0,  // variablesReference (no children)
                              DAP_VARIABLE_KIND_DATA, // kind
                              DAP_VARIABLE_ATTR_NONE  // attributes
        );
    }
}

/**
 * @brief Add internal CPU register variables to the variables array
 *
 * @param server The DAP server instance
 * @param info_message Buffer to write info message
 * @param info_message_size Size of info message buffer
 */
static void add_internal_registers_write_variables(DAPServer *server, char *info_message,
                                                   size_t info_message_size)
{
    snprintf(info_message, info_message_size, "Loading internal CPU registers\n");

    // Property kind with readonly attribute

    server->current_command.context.variables.variable_count = 0;

    // Register formatting
    char value_str[32];

    // Define the internal registers with their addresses
    struct
    {
        const char *name;
        uint16_t *reg_ptr;
        const char *type;
    } internal_regs[] = {
        {"PANC", &g_reg->reg_PANC, "octal"},     // Panel control
        {"LMP", &g_reg->reg_LMP, "octal"},       // Panel data display buffer register
        {"PCR", &g_reg->reg_PCR[gPIL], "octal"}, // Paging Control Register
        {"IIE", &g_reg->reg_IIE, "octal"},       // Internal interrupt enable register
        {"PID", &g_reg->reg_PID, "octal"},       // Priority interrupt detect register
        {"PIE", &g_reg->reg_PIE, "octal"},       // Priority interrupt enable register
        {"CCL", &g_reg->reg_CCL, "octal"},       // Cache clear register
        {"LCIL", &g_reg->reg_LCIL, "octal"},     // Lower cache inhibit limit register
        {"UCIL", &g_reg->reg_UCIL, "octal"},     // Upper cache inhibit limit register
        {"ECCR", &g_reg->reg_ECCR, "octal"},     // Error correction control register
    };

    const int num_regs = sizeof(internal_regs) / sizeof(internal_regs[0]);

    // Add each internal register to the variable array
    for (int i = 0; i < num_regs; i++)
    {
        // Format the register value in octal
        num_text(value_str, sizeof(value_str), *(internal_regs[i].reg_ptr), 16, false);

        // Add the register to the variable array
        add_variable_to_array(server,
                              internal_regs[i].name,  // name
                              value_str,              // value
                              internal_regs[i].type,  // type
                              -1,                     // memoryReference (-1 = not present)
                              0,                      // variablesReference (no children)
                              DAP_VARIABLE_KIND_DATA, // kind
                              DAP_VARIABLE_ATTR_NONE  // attributes
        );
    }
}
/**
 * @brief Add status flags from the STS register to the variables array
 *
 * @param server The DAP server instance
 * @param info_message Buffer to write info message
 * @param info_message_size Size of info message buffer
 */
static void add_status_flag_variables(DAPServer *server, char *info_message,
                                      size_t info_message_size)
{
    snprintf(info_message, info_message_size, "Loading CPU status flags\n");

    // Property kind with readonly attribute

    server->current_command.context.variables.variable_count = 0;

    // Status flag definitions with bit positions
    struct
    {
        const char *name;
        int bit_pos;
    } status_flags[] = {{"P", 0},      // Page Table Mode
                        {"T", 1},      // Rounging flag for floating point operations
                        {"K", 2},      // One bit accumulato
                        {"Z", 3},      // Error flag
                        {"Q", 4},      // Dynamic overflow flag
                        {"O", 5},      // Overflow flag
                        {"C", 6},      // Carry flag
                        {"M", 7},      // Multishift flag
                        {"PIL", 8},    // Program level
                        {"N100", 12},  // N100 flag (always 1)
                        {"SEXI", 13},  // Extended flag
                        {"PONI", 14},  // Memory management on flag
                        {"IONI", 15}}; // Interrupt system on flag

    const int num_flags = sizeof(status_flags) / sizeof(status_flags[0]);

    // Get the current STS register value
    uint16_t sts_value = gSTSr;

    // Add each flag to the variable array
    for (int i = 0; i < num_flags; i++)
    {
        // Get the bit value (special handling for PL which is 4 bits)
        bool value;
        char value_str[32];

        if (strcmp(status_flags[i].name, "PIL") == 0)
        {
            // Extract 4-bit PL field
            int pl_value = (sts_value >> 8) & 0x0F;
            snprintf(value_str, sizeof(value_str), "%d", pl_value);
        }
        else
        {
            // Extract 1-bit flags
            value = (sts_value >> status_flags[i].bit_pos) & 0x01;
            snprintf(value_str, sizeof(value_str), "%d", value);
        }

        // Create a display name with description
        char display_name[64];
        snprintf(display_name, sizeof(display_name), "%s", status_flags[i].name);

        // Add the flag to the variable array
        add_variable_to_array(server,
                              display_name, // name with description
                              value_str,    // value (true/false or numeric for PL)
                              strcmp(status_flags[i].name, "PIL") == 0 ? "integer"
                                                                       : "boolean", // type
                              -1,                         // memoryReference (-1 = not present)
                              0,                          // variablesReference (no children)
                              DAP_VARIABLE_KIND_PROPERTY, // kind
                              DAP_VARIABLE_ATTR_NONE      // attributes
        );
    }
}

/// @brief Get informaiton about a page table entry
/// @param PTe
/// @return
static char *get_page_table_entry_info(uint32_t p_te)
{

    static char debug_info[256];
    debug_info[0] = '\0';

    char memory_range[50];

    // Map to physical page
    uint16_t ppn = 0;
    if (STS_EXTENDED_ADDRESSING_IS_SET)
    {
        // Use lower 14-bit
        ppn = (uint16_t)(p_te & 0x3FFF);
    }
    else
    {
        // "normal" mode, use only the lower 9-bits
        ppn = (uint16_t)(p_te & 0x1FF);
    }

    p_te = p_te >> 16;

    if ((p_te & 1 << 15) != 0)
    {
        snprintf(debug_info + strlen(debug_info), sizeof(debug_info) - strlen(debug_info), "%s",
                 "[WPM]");
    }
    if ((p_te & 1 << 14) != 0)
    {
        snprintf(debug_info + strlen(debug_info), sizeof(debug_info) - strlen(debug_info), "%s",
                 "[RPM]");
    }
    if ((p_te & 1 << 13) != 0)
    {
        snprintf(debug_info + strlen(debug_info), sizeof(debug_info) - strlen(debug_info), "%s",
                 "[FPM]");
    }
    if ((p_te & 1 << 12) != 0)
    {
        snprintf(debug_info + strlen(debug_info), sizeof(debug_info) - strlen(debug_info), "%s",
                 "[WIP]");
    }
    if ((p_te & 1 << 11) != 0)
    {
        snprintf(debug_info + strlen(debug_info), sizeof(debug_info) - strlen(debug_info), "%s",
                 "[PGU]");
    }

    int ring = (int)((p_te >> 9) & 0x03);
    snprintf(debug_info, sizeof(debug_info), "[R:%d]", ring);

    char ppn_str[16];
    snprintf(ppn_str, sizeof(ppn_str), "[PPN:0x%04X]", ppn);
    snprintf(debug_info + strlen(debug_info), sizeof(debug_info) - strlen(debug_info), "%s",
             ppn_str);

    uint32_t start = ppn << 10;
    uint32_t end = start | 0x3FFF;

    snprintf(memory_range, sizeof(memory_range), " MEM[0x%06X:0x%06X]", start, end);
    snprintf(debug_info + strlen(debug_info), sizeof(debug_info) - strlen(debug_info), "%s",
             memory_range);

    return debug_info;
}

char *debugger_get_page_table_memory_range(uint32_t p_te)
{
    static char debug_info[256];
    debug_info[0] = '\0';
    (void)p_te; /* decoding the entry is not implemented; callers get "" */

    return debug_info;
}

static void add_page_mms_entries(DAPServer *server, char *info_message, size_t info_message_size)
{
    (void)info_message;
    (void)info_message_size;

    // Property kind with readonly attribute

    // Get PCR for current runlevel
    uint16_t r_pcr = g_reg->reg_PCR[gPIL];
    uint16_t pt = 0;
    uint16_t apt = 0;

    // decode PT and APT PCR
    if (r_pcr & (1 << 2))
    {
        // Sixteen page table mode
        pt = (r_pcr >> 11) & 0x0F;
        apt = (r_pcr >> 7) & 0x0F;
    }
    else
    {
        // Four page table mode
        pt = (r_pcr >> 9) & 0x03;
        apt = (r_pcr >> 7) & 0x03;
    }

    char display_name[64];
    if (pt == apt)
    {
        snprintf(display_name, sizeof(display_name), "PT %d APT %d", pt, apt);
    }
    else
    {
        snprintf(display_name, sizeof(display_name), "PT %d", pt);
    }

    char pt_str[32];
    snprintf(pt_str, sizeof(pt_str), "%d", pt);

    add_variable_to_array(server,
                          display_name,               // name with description
                          pt_str,                     // value
                          "memory",                   // type
                          -1,                         // memoryReference (-1 = not present)
                          SCOPE_ID_MEM_PT,            // variablesReference (no children)
                          DAP_VARIABLE_KIND_PROPERTY, // kind
                          DAP_VARIABLE_ATTR_NONE      // attributes
    );

    if (apt != pt)
    {
        snprintf(display_name, sizeof(display_name), "APT %d", apt);
        snprintf(pt_str, sizeof(pt_str), "%d", pt);

        add_variable_to_array(server,
                              display_name,               // name with description
                              pt_str,                     // value
                              "memory",                   // type
                              -1,                         // memoryReference (-1 = not present)
                              SCOPE_ID_MEM_APT,           // variablesReference (no children)
                              DAP_VARIABLE_KIND_PROPERTY, // kind
                              DAP_VARIABLE_ATTR_NONE      // attributes
        );
    }
}

/**
 * @brief Add page table entries to the variables array
 *
 * @param server The DAP server instance
 * @param info_message Buffer to write info message
 * @param info_message_size Size of info message buffer
 */
static void add_page_table_entries(DAPServer *server, char *info_message, size_t info_message_size,
                                   bool use_apt)
{
    (void)info_message;
    (void)info_message_size;

    // Property kind with readonly attribute

    // Get PCR for current runlevel
    uint16_t r_pcr = g_reg->reg_PCR[gPIL];
    uint16_t pt = 0;
    uint16_t apt = 0;
    PageTableMode ptm = Four; // Default to four page tables

    // decode PT and APT PCR
    if (r_pcr & (1 << 2))
    {
        // Sixteen page table mode
        pt = (r_pcr >> 11) & 0x0F;
        apt = (r_pcr >> 7) & 0x0F;
        ptm = Sixteen;
    }
    else
    {
        // Four page table mode
        pt = (r_pcr >> 9) & 0x03;
        apt = (r_pcr >> 7) & 0x03;
        ptm = Four;
    }

    if (use_apt)
    {
        pt = apt;
    }

    for (int vpn = 0; vpn < 64; vpn++)
    {
        uint32_t page_table_entry = mms_get_page_table_entry(pt, vpn, ptm);

        char vpn_str[32];
        snprintf(vpn_str, sizeof(vpn_str), "%d", vpn);

        add_variable_to_array(server,
                              vpn_str,                                     // name
                              get_page_table_entry_info(page_table_entry), // value
                              "memory",                                    // type
                              -1,                         // memoryReference (-1 = not present)
                              0,                          // variablesReference
                              DAP_VARIABLE_KIND_PROPERTY, // kind
                              DAP_VARIABLE_ATTR_NONE      // attributes
        );
    }
}

/**
 * @brief Handle DAP variables request
 *
 * This function provides variables for the requested container (scope).
 * It creates variables based on CPU state, memory content, etc.
 *
 * @param server The DAP server instance
 * @return int 0 on success, non-zero on failure
 */
static int cmd_variables_in_radix(DAPServer *server);

/* variables: in hex when the request has format {"hex": true}, else in the session's radix */
static int cmd_variables(DAPServer *server)
{
    if (!server)
    {
        return -1;
    }
    s_radix_override = server->current_command.context.variables.format_options.hex
                           ? (int)DBG_RADIX_HEX
                           : -1;
    int r = cmd_variables_in_radix(server);
    s_radix_override = -1;
    return r;
}

static int cmd_variables_in_radix(DAPServer *server)
{
    if (!server)
    {
        return -1;
    }

    // Extract variables reference from the command context
    int variables_reference = server->current_command.context.variables.variables_reference;


    // Buffer for informational messages
    char info_message[256] = {0};

    // Reset variable array count
    server->current_command.context.variables.variable_count = 0;
    server->current_command.context.variables.variable_array = NULL;

    // Handle different variable reference types
    switch (variables_reference)
    {
    case SCOPE_ID_LOCALS:
    {
        // Use our helper function for local variables (C debug info or assembly)
        add_local_variables(server, info_message, sizeof(info_message));
        break;
    }

    case SCOPE_ID_GLOBALS:
    {
        add_global_variables(server, info_message, sizeof(info_message));
        break;
    }

    case SCOPE_ID_REGISTERS:
    {
        // Use our helper function for register variables
        add_register_variables(server, info_message, sizeof(info_message));
        break;
    }

    case SCOPE_ID_LEVELS:
    {
        // Use our helper function for level variables
        add_level_variables(server, info_message, sizeof(info_message));
        break;
    }
    case SCOPE_ID_INTERNAL_REGISTERS_READ:
    {
        // Use our helper function for internal registers variables
        add_internal_registers_read_variables(server, info_message, sizeof(info_message));
        break;
    }
    case SCOPE_ID_INTERNAL_REGISTERS_WRITE:
    {
        // Use our helper function for internal registers variables
        add_internal_registers_write_variables(server, info_message, sizeof(info_message));
        break;
    }

    case SCOPE_ID_STATUS_FLAGS:
    {
        // Use our helper function for status flag variables
        add_status_flag_variables(server, info_message, sizeof(info_message));
        break;
    }

    case SCOPE_ID_MEM_MMS:
    {
        // Fetch page table entries for PT
        add_page_mms_entries(server, info_message, sizeof(info_message));
        break;
    }

    case SCOPE_ID_MEM_PT:
    {
        // Fetch page table entries for PT
        add_page_table_entries(server, info_message, sizeof(info_message), false);
        break;
    }

    case SCOPE_ID_MEM_APT:
    {
        // Fetch page table entries for APT
        add_page_table_entries(server, info_message, sizeof(info_message), true);
        break;
    }

    default:
        if (variables_reference >= SCOPE_ID_PIL_BASE && variables_reference <= SCOPE_ID_PIL_END)
        {
            add_pil_register_variables(server, variables_reference - SCOPE_ID_PIL_BASE);
        }
        else if (variables_reference >= SCOPE_ID_VIEW_BASE &&
                 variables_reference < SCOPE_ID_VIEW_BASE + SCOPE_ID_VIEW_MAX)
        {
            // an array or record a typed variable opens to (add_typed_variable)
            add_view_children(server, variables_reference - SCOPE_ID_VIEW_BASE);
        }
        else
        {
            dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE,
                                            "Unknown variable reference\n");
        }
        break;
    }

    // Output info message if we have one
    if (info_message[0] != '\0')
    {
        dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE, info_message);
    }

    // The variables will be used by handle_variables and converted to JSON
    // We don't need to clean up here, as the caller (handle_variables) will handle it
    // This is intentional to allow the response to be sent before freeing the memory

    return 0;
}

/// @brief Update a DAP response stack frame with the given memory reference
/// @param server DAP server instance
/// @param frame_index Index of the frame in the stack trace
/// @param frame_id Unique ID of the frame
/// @param memory_reference Memory reference of the frame
/// @param entry_point Entry point of the frame
/// @return 0 on success, -1 on failure
void debugger_update_stack_frame(DAPServer *server, int frame_index, int frame_id,
                                 uint16_t memory_reference, uint16_t entry_point)
{
    // Initialize the frame
    DAPStackFrame *frame = &server->current_command.context.stack_trace.frames[frame_index];
    frame->id = frame_id;
    frame->name = NULL;
    frame->source_path = NULL;
    frame->source_name = NULL;
    frame->line = 0;
    frame->column = 0;
    frame->end_line = 0;
    frame->end_column = 0;
    frame->can_restart = false;
    frame->instruction_pointer_reference = -1; // -1 means no instruction pointer reference
    frame->module_id = NULL;
    frame->presentation_hint = DAP_FRAME_PRESENTATION_NORMAL;

    // Try to get symbol information if we have a symbol table
    // Get source location information
    int line = symbols_get_line(s_symbol_tables.symbol_table_map, memory_reference);
    const char *file = symbols_get_file(s_symbol_tables.symbol_table_map, memory_reference);
    const symbol_entry_t *symbol =
        symbols_lookup_by_address(s_symbol_tables.symbol_table_aout, entry_point);

    if (line > 0 && file)
    {
        // We found source information
        frame->line = line;
        frame->source_path = resolve_source_path(server, file);

        // Extract source name from resolved path
        const char *name = frame->source_path ? strrchr(frame->source_path, '/') : NULL;
        if (name)
        {
            frame->source_name = strdup(name + 1);
        }
        else
        {
            frame->source_name = strdup(file);
        }

        // Create a frame name from the symbol or PC

        char frame_name[256];

        // If we have a symbol, use it to create a frame name
        if (symbol && symbol->name)
        {
            char at[24];
            num_text(at, sizeof at, (uint32_t)memory_reference, 16, false);
            snprintf(frame_name, sizeof(frame_name), "%s at %s", symbol->name, at);
        }
        else
        {
            // No symbol, use PC as frame name
            if (symbol && symbol->name)
            {
                char at[24];
                num_text(at, sizeof at, (uint32_t)memory_reference, 16, false);
                snprintf(frame_name, sizeof(frame_name), "%s at %s", symbol->name, at);
            }
            else
            {
                char at[24];
                num_text(at, sizeof at, (uint32_t)memory_reference, 16, false);
                snprintf(frame_name, sizeof(frame_name), "frame at %s", at);
            }
        }

        frame->name = strdup(frame_name);

        // Log the source mapping
        char log_msg[256];
        snprintf(log_msg, sizeof(log_msg), "PC %06o mapped to %s:%d\n", memory_reference, file,
                 line);
        dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE, log_msg);
    }
    else
    {
        // No source information found, use PC as frame name
        char frame_name[256];
        char at[24];
        num_text(at, sizeof at, (uint32_t)memory_reference, 16, false);
        snprintf(frame_name, sizeof(frame_name), "frame at %s", at);
        frame->name = strdup(frame_name);
    }

    // Set instruction pointer reference (Enables disassembly of the current instruction)
    frame->instruction_pointer_reference = memory_reference;
}

/// @brief Floor line-table lookup constrained to a function's [lo,hi] range.
///
/// Mirrors libsymbols' find_source_entry (highest LINE entry whose address is
/// <= addr) but rejects any entry outside [lo,hi]. Used for stackTrace frame
/// attribution so a PC sitting in a gap between functions is not labelled with
/// an adjacent compilation unit's file/line (the line table is global; a plain
/// nearest-match bleeds across object boundaries). Returns NULL if no LINE
/// entry of this function precedes addr.
static const symbol_entry_t *frame_line_entry_in_range(const symbol_table_t *t, uint16_t addr,
                                                       uint16_t lo, uint16_t hi)
{
    if (!t)
    {
        return NULL;
    }
    const symbol_entry_t *floor = NULL;
    for (size_t i = 0; i < t->count; i++)
    {
        const symbol_entry_t *e = &t->entries[i];
        if (e->type != SYMBOL_TYPE_LINE)
        {
            continue;
        }
        if (e->address > addr) // only entries at/below the query PC
        {
            continue;
        }
        if (e->address < lo || e->address > hi) // must belong to this function
        {
            continue;
        }
        if (!floor || e->address > floor->address ||
            (e->address == floor->address && e->line > floor->line))
        {
            floor = e;
        }
    }
    return floor;
}

/**
 * @brief Walk the B-register chain to build a C-level call stack.
 *
 * The ND-100 csav/cret calling convention stores:
 *   B[0] = saved old B (frame link)
 *   B[1] = return address
 *
 * We walk this chain from the current B register value to
 * reconstruct the full C call stack. Results are written into
 * the stack_trace circular buffer, replacing the existing frames.
 */
static void rebuild_stack_from_b_chain(void)
{
    if (!s_symbol_tables.debug_info)
    {
        return;
    }

    /* Only rebuild if current PC is inside a known C function */
    symbol_function_t *cur_func = symbols_find_function_at(s_symbol_tables.debug_info, gPC);
    if (!cur_func)
    {
        return;
    }

    /*
     * First pass: collect frames into a temporary array.
     * Frame 0 = current (newest), Frame N = oldest.
     */
    struct
    {
        uint16_t pc;
        uint16_t entry_point;
        uint16_t return_address;
        uint16_t b_reg;
    } tmp_frames[MAX_STACK_FRAMES];
    int nframes = 0;

    /* Frame 0: current location */
    tmp_frames[0].pc = gPC;
    tmp_frames[0].entry_point = cur_func->start_address;
    tmp_frames[0].return_address = 0;
    tmp_frames[0].b_reg = gB;
    nframes = 1;

    /* Walk B-register chain */
    uint16_t current_b = gB;

    while (nframes < MAX_STACK_FRAMES && current_b != 0)
    {
        // Trap-free debugger reads (see dbg_read_data). A corrupted B-chain
        // points at unmapped/protected pages; the plain ReadVirtualMemory() path
        // would raise an emulated PF/MPV -> interrupt(14) -> longjmp(cpu_jmp_buf),
        // tearing out of this DAP handler and tripping the stack protector.
        // dbg_read_data returns -1 on a bad page, making the guard below fire.
        int old_b_word = dbg_read_data(current_b);
        int ret_addr_word = dbg_read_data(current_b + 1);

        if (old_b_word == -1 || ret_addr_word == -1)
        {
            break;
        }

        uint16_t old_b = (uint16_t)old_b_word;
        uint16_t ret_addr = (uint16_t)ret_addr_word;

        /* Sanity: B should not point to itself */
        if (old_b == current_b)
        {
            break;
        }

        /* Return address in the calling function */
        tmp_frames[nframes].pc = ret_addr;
        tmp_frames[nframes].return_address = ret_addr;
        tmp_frames[nframes].b_reg = old_b;

        symbol_function_t *fn = symbols_find_function_at(s_symbol_tables.debug_info, ret_addr);
        tmp_frames[nframes].entry_point = fn ? fn->start_address : ret_addr;

        nframes++;

        if (old_b == 0)
        {
            break;
        }
        current_b = old_b;
    }

    /*
     * Second pass: store into the circular buffer in the order
     * the existing cmd_stack_trace expects.
     * Index 0 = oldest, current_frame = newest.
     */
    memset(&s_stack_trace, 0, sizeof(s_stack_trace));
    s_stack_trace.frame_count = nframes;

    for (int i = 0; i < nframes; i++)
    {
        /* Oldest frame (tmp_frames[nframes-1]) goes to index 0,
         * newest (tmp_frames[0]) goes to index nframes-1. */
        int dst = nframes - 1 - i;
        s_stack_trace.frames[dst].pc = tmp_frames[i].pc;
        s_stack_trace.frames[dst].entry_point = tmp_frames[i].entry_point;
        s_stack_trace.frames[dst].return_address = tmp_frames[i].return_address;
        s_stack_trace.frames[dst].b_reg = tmp_frames[i].b_reg;
        s_stack_trace.frames[dst].operand = 0;
    }
    s_stack_trace.current_frame = nframes - 1;
}

/**
 * @brief Handle DAP stackTrace request
 *
 * This function creates a stack trace response with the current call stack,
 * including source file locations and line numbers. In this implementation,
 * we create at least one stack frame for the current PC location.
 *
 * @param server The DAP server instance
 * @return int 0 on success, -1 on failure
 */
static int cmd_stack_trace(DAPServer *server)
{
    if (!server)
    {
        dap_server_send_output_category(server, DAP_OUTPUT_STDERR,
                                        "Error: Invalid server instance\n");
        return -1;
    }

    /* If we have C debug info, rebuild stack from B-register chain */
    if (s_symbol_tables.debug_info)
    {
        rebuild_stack_from_b_chain();
    }

    // Attached, and no instruction run since (a program that waits in a monitor call): the one frame
    // there is, where the CPU stands
    if (s_stack_trace.frame_count == 0)
    {
        debugger_build_stack_trace(gPC, 0);
    }

    // Validate stack trace availability
    if (s_stack_trace.frame_count == 0)
    {
        dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE, "No stack trace available\n");
        return -1;
    }

    // Extract and validate request parameters
    int stack_levels = server->current_command.context.stack_trace.levels;
    int stack_start_frame = server->current_command.context.stack_trace.start_frame;
    int frame_count = s_stack_trace.frame_count;

    // Validate input parameters
    if (stack_start_frame < 0)
    {
        dap_server_send_output_category(server, DAP_OUTPUT_STDERR,
                                        "Error: Invalid start frame requested\n");
        return -1;
    }

    // Calculate number of frames to return
    // Per DAP spec: levels == 0 means return all frames
    int frames_to_return;
    if (stack_levels <= 0)
    {
        frames_to_return = frame_count - stack_start_frame;
    }
    else
    {
        frames_to_return = stack_levels;
        if (frames_to_return > (frame_count - stack_start_frame))
        {
            frames_to_return = frame_count - stack_start_frame;
        }
    }

    // If no frames to return after calculations, return empty result
    if (frames_to_return <= 0)
    {
        server->current_command.context.stack_trace.frame_count = 0;
        server->current_command.context.stack_trace.total_frames = frame_count;
        server->current_command.context.stack_trace.frames = NULL;
        return 0;
    }

    // Allocate memory for the stack frames
    server->current_command.context.stack_trace.frame_count = frames_to_return;
    server->current_command.context.stack_trace.total_frames = frame_count;
    server->current_command.context.stack_trace.frames =
        malloc(sizeof(DAPStackFrame) * frames_to_return);

    // Check for allocation failure
    if (!server->current_command.context.stack_trace.frames)
    {
        dap_server_send_output_category(server, DAP_OUTPUT_STDERR,
                                        "Error: Failed to allocate memory for stack frames\n");
        return -1;
    }

    // Fill in the stack frames in reverse order (most recent first)
    for (int i = 0; i < frames_to_return; i++)
    {
        // Calculate frame index - we want to go from newest to oldest
        // current_frame points to the newest frame, so we start there and go backwards
        int frame_idx = (s_stack_trace.current_frame - i + MAX_STACK_FRAMES) % MAX_STACK_FRAMES;

        // For the currrent frame, update PC
        if (frame_idx == s_stack_trace.current_frame)
        {
            s_stack_trace.frames[frame_idx].pc = gPC;
        }

        uint16_t memory_reference = s_stack_trace.frames[frame_idx].pc;
        uint16_t entry_point = s_stack_trace.frames[frame_idx].entry_point;

        // Update frame with enhanced information
        DAPStackFrame *frame = &server->current_command.context.stack_trace.frames[i];
        frame->id = frame_idx;
        frame->name = NULL;
        frame->source_path = NULL;
        frame->source_name = NULL;
        frame->line = 0;
        frame->column = 0;
        frame->end_line = 0;
        frame->end_column = 0;
        frame->can_restart = false;
        frame->instruction_pointer_reference = memory_reference;
        frame->module_id = NULL;
        frame->presentation_hint = DAP_FRAME_PRESENTATION_NORMAL;


        // Try to get symbol information - check multiple symbol tables
        const symbol_entry_t *symbol = NULL;
        const char *c_func_name = NULL;

        // Try C debug info first (most specific for C programs)
        if (s_symbol_tables.debug_info)
        {
            symbol_function_t *cfn =
                symbols_find_function_at(s_symbol_tables.debug_info, entry_point);
            if (cfn)
            {
                c_func_name = cfn->name;
            }
        }

        // Try AOUT symbols (most common for binaries)
        if (!c_func_name && s_symbol_tables.symbol_table_aout)
        {
            symbol = symbols_lookup_by_address(s_symbol_tables.symbol_table_aout, entry_point);
        }

        // Try MAP symbols (for assembly programs)
        if (!c_func_name && (!symbol || !symbol->name) && s_symbol_tables.symbol_table_map)
        {
            symbol = symbols_lookup_by_address(s_symbol_tables.symbol_table_map, entry_point);
        }

        // Try STABS symbols as last resort
        if (!c_func_name && (!symbol || !symbol->name) && s_symbol_tables.symbol_table_stabs)
        {
            symbol = symbols_lookup_by_address(s_symbol_tables.symbol_table_stabs, entry_point);
        }

        if (c_func_name)
        {
            frame->name = strdup(c_func_name);
            frame->valid_symbol = true;
            frame->symbol_entry_point = entry_point;
        }
        else if (symbol && symbol->name)
        {
            frame->name = strdup(symbol->name);
            frame->valid_symbol = true;
            frame->symbol_entry_point = entry_point;
        }
        else
        {
            frame->name = strdup("<unknown>");
            frame->valid_symbol = false;
        }

        /*
        for (int i = 0; i < symbol_tables.symbol_table_aout->count; i++)
        {
            const symbol_entry_t *symbol = &symbol_tables.symbol_table_aout->entries[i];
            if (symbol->address == entry_point)
            {
                LOG(LOG_CAT_DAP, LOG_DEBUG, "Symbol found: %s at %06o\n", symbol->name, symbol->address);
            }
        }
        */

        // Get source location information.
        int line = 0;
        const char *file = NULL;

        // If we have C debug info, resolve the file/line WITHIN the containing
        // function's address range. The line table is global, so a plain
        // nearest-match attributes a PC in an inter-function gap (or a garbage
        // frame from a corrupted stack) to an adjacent unit's file/line. Bound
        // it to [start_address, end_address] to keep frame attribution honest.
        symbol_function_t *lfn =
            s_symbol_tables.debug_info
                ? symbols_find_function_at(s_symbol_tables.debug_info, memory_reference)
                : NULL;

        if (s_symbol_tables.debug_info && !lfn)
        {
            // C debug info present, but this PC is outside every known C
            // function (garbage / assembly-rooted frame): leave source blank
            // rather than mislabel it with a neighbouring symbol's line.
        }
        else if (lfn)
        {
            const symbol_table_t *tbls[3] = {
                s_symbol_tables.symbol_table_stabs, // C line entries live here
                s_symbol_tables.symbol_table_map,
                s_symbol_tables.symbol_table_aout,
            };
            for (int t = 0; t < 3 && (!line || !file); t++)
            {
                const symbol_entry_t *e = frame_line_entry_in_range(
                    tbls[t], memory_reference, lfn->start_address, lfn->end_address);
                if (e)
                {
                    line = e->line;
                    file = e->filename;
                }
            }
        }
        else
        {
            // No C debug info (assembly / SINTRAN): original nearest-match
            // across MAP -> STABS -> AOUT.
            if (s_symbol_tables.symbol_table_map)
            {
                line = symbols_get_line(s_symbol_tables.symbol_table_map, memory_reference);
                file = symbols_get_file(s_symbol_tables.symbol_table_map, memory_reference);
            }
            if ((!line || !file) && s_symbol_tables.symbol_table_stabs)
            {
                line = symbols_get_line(s_symbol_tables.symbol_table_stabs, memory_reference);
                file = symbols_get_file(s_symbol_tables.symbol_table_stabs, memory_reference);
            }
            if ((!line || !file) && s_symbol_tables.symbol_table_aout)
            {
                line = symbols_get_line(s_symbol_tables.symbol_table_aout, memory_reference);
                file = symbols_get_file(s_symbol_tables.symbol_table_aout, memory_reference);
            }
        }

        if (line > 0 && file)
        {
            // We found source information
            frame->line = line;

            // Resolve basename to full path using source_paths
            frame->source_path = resolve_source_path(server, file);

            // Extract source name from resolved path
            const char *name = frame->source_path ? strrchr(frame->source_path, '/') : NULL;
            if (name)
            {
                frame->source_name = strdup(name + 1);
            }
            else
            {
                frame->source_name = strdup(file);
            }
        }

        // Set presentation hint based on frame type
        if (symbol && symbol->type == SYMBOL_TYPE_FUNCTION)
        {
            frame->presentation_hint = DAP_FRAME_PRESENTATION_NORMAL;
        }
        else
        {
            frame->presentation_hint = DAP_FRAME_PRESENTATION_LABEL;
        }
    }

    return 0;
}

/**
 * @brief Callback for setting exception breakpoints
 *
 * @param server The DAP server
 * @return int 0 on success, non-zero on failure
 */
static int on_set_exception_breakpoints(DAPServer *server)
{
    if (!server)
    {
        return -1;
    }

    // Access filter data from the server's current command context
    size_t filter_count = server->current_command.context.exception.filter_count;
    size_t condition_count = server->current_command.context.exception.condition_count;

    if (filter_count > 0)
    {
        // None is offered (hide_exception_filters): the machine's own interrupts and faults do not
        // stop it for the debugger. Accepting one would let the user wait for a stop that never comes.
        return dap_server_refuse(server,
                                 "Stopping at exceptions is not possible: set a breakpoint in "
                                 "the interrupt routine instead");
    }

    // Log the received exception filters
    LOG(LOG_CAT_DAP, LOG_DEBUG, "Received %zu exception filters and %zu conditions\n", filter_count,
        condition_count);

    // TODO: Implement exception breakpoint handling
    return 0;
}

/// @brief Can the conditions of a breakpoint be read? If not the client is told now: a condition that
///        cannot be read would never stop, which looks as if the program never came there
/// @return true, or false with bp->verified false and bp->message the reason
static bool conditions_are_good(DAPBreakpoint *bp, const char *condition, const char *hit_condition)
{
    char msg[256];
    BkptHitRule rule;
    const char *const wrong = condition && *condition ? expr_eval_check(condition) : NULL;
    if (wrong)
    {
        snprintf(msg, sizeof msg, "The condition cannot be read: %s: %s", wrong, condition);
    }
    else if (!bkpt_hit_condition_read(hit_condition, &rule))
    {
        snprintf(
            msg, sizeof msg,
            "The hit condition cannot be read: %s (a number N of 1 or more stops the Nth time; "
            "also >= N, > N, <= N, < N, and %% N for every Nth time)",
            hit_condition);
    }
    else
    {
        return true;
    }
    bp->verified = false;
    free((void *)bp->message);
    bp->message = strdup(msg);
    return false;
}

/**
 * @brief Command callback for setting breakpoints
 *
 * @param server DAP server instance
 * @return int 0 on success, non-zero on failure
 */
static int cmd_set_breakpoints(DAPServer *server)
{
    if (!server)
    {
        return -1;
    }

    // Extract source file info from breakpoint context
    const char *source_path = server->current_command.context.breakpoint.source_path;
    int breakpoint_count = server->current_command.context.breakpoint.breakpoint_count;

    if (dump_refuses_breakpoints(server->current_command.context.breakpoint.breakpoints,
                                 breakpoint_count))
    {
        return 0;
    }

    if (!source_path || breakpoint_count < 0)
    {
        LOG(LOG_CAT_DAP, LOG_WARN, "Missing required breakpoint information\n");
        return -1;
    }
    // An empty list is the client removing the last breakpoint of the source (DAP
    // setBreakpoints replaces the whole set; VS Code sends it when the last one is removed):
    // the old ones go. Refused here before, it left them armed and the program stopped there
    // again after "continue" (nd-lang docs/BUGS.md P4).
    // Only this source's: the breakpoints of the other source files (the other units of the
    // program) stay.
    if (breakpoint_count == 0)
    {
        bkpt_manager_clear_source(source_path);
        return 0;
    }

    // Get filename from path
    const char *source_name = strrchr(source_path, '/');
    if (source_name)
    {
        source_name++; // Skip the slash
    }
    else
    {
        source_name = source_path; // No slash found, use the whole path
    }

    LOG(LOG_CAT_DAP, LOG_DEBUG, "Setting %d breakpoints in %s\n", breakpoint_count, source_path);

    // Clear the user breakpoints of this source only: instruction/function/data breakpoints and
    // the breakpoints of other source files stay
    bkpt_manager_clear_source(source_path);

    // Process each breakpoint
    for (int i = 0; i < breakpoint_count; i++)
    {
        DAPBreakpoint *bp = &server->current_command.context.breakpoint.breakpoints[i];

        bool valid_symbol = false;
        uint16_t address = 0;
        uint16_t diff = 0;

        // Try multiple symbol tables in order of preference

        // 1. Try STABS (most detailed for C/mixed programs)
        if (!valid_symbol && s_symbol_tables.symbol_table_stabs)
        {
            valid_symbol = symbols_find_address(s_symbol_tables.symbol_table_stabs, source_path,
                                                &address, &diff, bp->line);
        }

        // 2. Try MAP file (reliable for assembly)
        if (!valid_symbol && s_symbol_tables.symbol_table_map)
        {
            valid_symbol = symbols_find_address(s_symbol_tables.symbol_table_map, source_path,
                                                &address, &diff, bp->line);
        }

        // 3. Try AOUT (last resort - function symbols)
        if (!valid_symbol && s_symbol_tables.symbol_table_aout && str_ends_with(source_path, ".s"))
        {
            // For assembly files, try to find by label/function name
            // This is a fallback for when line mapping doesn't work
            valid_symbol = symbols_find_address(s_symbol_tables.symbol_table_aout, source_path,
                                                &address, &diff, bp->line);
        }

        if (!valid_symbol)
        {
            char msg[256];
            snprintf(
                msg, sizeof(msg),
                "Warning: Could not map %s line %d to memory address (no symbol table entry)\n",
                source_path, bp->line);
            dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE, msg);

            bp->verified = false;
            bp->message = strdup(msg);
            continue;
        }

        /* Accept inexact matches: the srcmap often has multiple source lines
         * mapping to the same address (e.g., function prologue), and the symbol
         * table deduplicates by address, keeping only the first line.  A small
         * diff is normal and the resolved address is still correct. */
        if (diff != 0 && diff <= 10)
        {
            char msg[256];
            snprintf(msg, sizeof(msg),
                     "Mapped %s line %d to nearest address %06o (nearest line differs by %d)\n",
                     source_path, bp->line, address, diff);
            dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE, msg);
        }
        else if (diff > 10)
        {
            char msg[256];
            snprintf(msg, sizeof(msg),
                     "Warning: Could not map %s line %d to memory address (nearest line differs by "
                     "%d)\n",
                     source_path, bp->line, diff);
            dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE, msg);

            bp->verified = false;
            bp->message = strdup(msg);
            continue;
        }

        if (!conditions_are_good(bp, bp->condition, bp->hit_condition))
        {
            continue;
        }
        bp->verified = true;

        // Add the breakpoint to the manager
        bkpt_manager_add(address,           // Memory address
                         BP_TYPE_USER,      // Type of breakpoint
                         bp->condition,     // Optional condition expression
                         bp->hit_condition, // Optional hit condition
                         bp->log_message    // Optional log message
        );
        bkpt_manager_set_source((uint16_t)address, source_path);
        // the program's code at that address, when the source map has it (CODE line): the
        // breakpoint then fires only in this program (cpu_bkpt.c, entry_code_matches)
        {
            const symbol_code_t *code =
                symbols_find_code(s_symbol_tables.debug_info, (uint16_t)address);
            if (code)
            {
                bkpt_manager_expect_code((uint16_t)address, code->words, code->count);
            }
        }

        // Log the breakpoint addition
        char msg[256];
        snprintf(msg, sizeof(msg), "Added breakpoint at address %06o (line %d)\n", address,
                 bp->line);
        dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE, msg);
    }

    // Send console output about the setup
    char output_msg[256];
    snprintf(output_msg, sizeof(output_msg), "Set %d breakpoints in %s\n", breakpoint_count,
             source_name);
    dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE, output_msg);

    return 0;
}

static int cmd_set_instruction_breakpoints(DAPServer *server)
{
    if (!server)
    {
        return -1;
    }

    InstructionBreakpointCommandContext *ctx =
        &server->current_command.context.instruction_breakpoint;
    int count = ctx->breakpoint_count;

    if (dump_refuses_breakpoints(ctx->breakpoints, count))
    {
        return 0;
    }

    if (count <= 0)
    {
        // Clear instruction breakpoints only, preserve source/function/data BPs
        bkpt_manager_clear_type(BP_TYPE_INSTRUCTION);
        dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE,
                                        "Cleared all instruction breakpoints\n");
        return 0;
    }

    // Clear existing instruction breakpoints and set new ones
    bkpt_manager_clear_type(BP_TYPE_INSTRUCTION);

    for (int i = 0; i < count; i++)
    {
        uint16_t address = (uint16_t)(ctx->addresses[i] + (ctx->offsets ? ctx->offsets[i] : 0));

        const char *const condition = ctx->conditions ? ctx->conditions[i] : NULL;
        const char *const hit_condition = ctx->hit_conditions ? ctx->hit_conditions[i] : NULL;
        if (!conditions_are_good(&ctx->breakpoints[i], condition, hit_condition))
        {
            continue;
        }
        bkpt_manager_add(address, BP_TYPE_INSTRUCTION, condition, hit_condition,
                         NULL // log message
        );

        ctx->breakpoints[i].verified = true;
        ctx->breakpoints[i].instruction_reference = address;

        char msg[256];
        snprintf(msg, sizeof(msg), "Added instruction breakpoint at address %06o\n", address);
        dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE, msg);
    }

    char output_msg[256];
    snprintf(output_msg, sizeof(output_msg), "Set %d instruction breakpoints\n", count);
    dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE, output_msg);

    return 0;
}

/**
 * @brief Handle dataBreakpointInfo request - query if a data breakpoint is supported
 *
 * For nd100x, we support watchpoints on any 16-bit memory address.
 * The dataId is the address as an octal string (matching nd100x convention).
 */
static int cmd_data_breakpoint_info(DAPServer *server)
{
    if (!server)
    {
        return -1;
    }

    DataBreakpointInfoCommandContext *ctx = &server->current_command.context.data_breakpoint_info;

    if (on_dump())
    {
        ctx->data_id = NULL;
        ctx->description = strdup(DUMP_REFUSAL);
        return 0;
    }

    // Resolve name to address: try symbol lookup first, then numeric parse
    uint32_t address = 0;
    bool valid = false;
    const char *resolved_name = NULL;
    int pil = -1; // from an "@N" suffix on the name; -1 = any level

    if (ctx->name)
    {
        // Strip address space prefix if present
        const char *lookup_name = ctx->name;
        if (strncmp(lookup_name, "phys:", 5) == 0)
        {
            lookup_name += 5;
        }
        else if (strncmp(lookup_name, "P:", 2) == 0)
        {
            lookup_name += 2;
        }
        else if (strncmp(lookup_name, "ispace:", 7) == 0)
        {
            lookup_name += 7;
        }
        else if (strncmp(lookup_name, "I:", 2) == 0)
        {
            lookup_name += 2;
        }
        else if (strncmp(lookup_name, "dspace:", 7) == 0)
        {
            lookup_name += 7;
        }
        else if (strncmp(lookup_name, "D:", 2) == 0)
        {
            lookup_name += 2;
        }

        // Strip an "@N" PIL suffix (N = 0..15): the dataId carries it to setDataBreakpoints,
        // which parses "@PIL" (below). Before, the suffix was left on the name, so the number
        // parse failed and every PIL-qualified watch ("dspace:0x16@1") was refused.
        char name_buf[128];
        snprintf(name_buf, sizeof name_buf, "%s", lookup_name);
        char *at_sign = strrchr(name_buf, '@');
        if (at_sign)
        {
            char *pil_end = NULL;
            long p = strtol(at_sign + 1, &pil_end, 10);
            if (pil_end != at_sign + 1 && *pil_end == '\0' && p >= 0 && p <= 15)
            {
                pil = (int)p;
                *at_sign = '\0';
            }
        }
        lookup_name = name_buf;

        // Try symbol lookup across all loaded symbol tables
        const symbol_entry_t *sym = NULL;
        if (!sym && s_symbol_tables.symbol_table_aout)
        {
            sym = symbols_lookup_by_name(s_symbol_tables.symbol_table_aout, lookup_name);
        }
        if (!sym && s_symbol_tables.symbol_table_map)
        {
            sym = symbols_lookup_by_name(s_symbol_tables.symbol_table_map, lookup_name);
        }
        if (!sym && s_symbol_tables.symbol_table_stabs)
        {
            sym = symbols_lookup_by_name(s_symbol_tables.symbol_table_stabs, lookup_name);
        }

        if (sym)
        {
            address = sym->address;
            resolved_name = sym->name;
            valid = true;
        }
        else
        {
            // Fall back to parsing as numeric address (hex 0x..., octal, decimal)
            char *endptr = NULL;
            unsigned long val = strtoul(lookup_name, &endptr, 0);
            if (endptr && endptr != lookup_name && *endptr == '\0')
            {
                address = (uint32_t)val;
                valid = true;
            }
        }
    }

    if (valid)
    {
        // Determine address space from prefix
        char space_char = 'V';
        const char *space = "virtual";
        if (ctx->name)
        {
            if (strncmp(ctx->name, "phys:", 5) == 0 || strncmp(ctx->name, "P:", 2) == 0)
            {
                space_char = 'P';
                space = "physical";
            }
            else if (strncmp(ctx->name, "ispace:", 7) == 0 || strncmp(ctx->name, "I:", 2) == 0)
            {
                space_char = 'I';
                space = "ispace";
            }
            else if (strncmp(ctx->name, "dspace:", 7) == 0 || strncmp(ctx->name, "D:", 2) == 0)
            {
                space_char = 'D';
                space = "dspace";
            }
        }

        // Return a dataId that encodes address space + address (octal)
        // Format: "V:000040" virtual, "P:000040" physical, "I:000040" ispace, "D:000040" dspace
        char data_id[32];
        if (pil >= 0)
        {
            snprintf(data_id, sizeof(data_id), "%c:%06o@%d", space_char, address, pil);
        }
        else
        {
            snprintf(data_id, sizeof(data_id), "%c:%06o", space_char, address);
        }
        ctx->data_id = strdup(data_id);

        char desc[128];
        char at[24];
        num_text(at, sizeof at, (uint32_t)address, 16, false);
        if (resolved_name)
        {
            snprintf(desc, sizeof(desc), "Watch '%s' at %s address %s", resolved_name, space, at);
        }
        else
        {
            snprintf(desc, sizeof(desc), "Watch %s memory at address %s", space, at);
        }
        ctx->description = strdup(desc);

        // nd100x supports all access types
        ctx->supports_read = true;
        ctx->supports_write = true;
        ctx->supports_read_write = true;
        ctx->can_persist = false;
    }
    else
    {
        // Not a valid symbol or address
        ctx->data_id = NULL;
        char desc[256];
        snprintf(desc, sizeof(desc), "Unknown symbol or address: '%s'", ctx->name ? ctx->name : "");
        ctx->description = strdup(desc);
        ctx->supports_read = false;
        ctx->supports_write = false;
        ctx->supports_read_write = false;
        ctx->can_persist = false;
    }

    return 0;
}

/**
 * @brief Handle setDataBreakpoints request - set memory watchpoints
 *
 * Uses the nd100x watchpoint API (watchpoint_add/remove/clear) to set
 * hardware-style memory watchpoints for read, write, or readWrite access.
 */
static int cmd_set_data_breakpoints(DAPServer *server)
{
    if (!server)
    {
        return -1;
    }

    SetDataBreakpointsCommandContext *ctx = &server->current_command.context.set_data_breakpoints;
    int count = ctx->breakpoint_count;

    if (dump_refuses_breakpoints(ctx->breakpoints, count))
    {
        return 0;
    }

    // Always clear existing watchpoints first (DAP spec: setDataBreakpoints replaces all)
    bkpt_watchpoint_clear();
    bkpt_phys_watchpoint_clear();

    if (count <= 0)
    {
        dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE,
                                        "Cleared all data breakpoints (watchpoints)\n");
        return 0;
    }

    for (int i = 0; i < count; i++)
    {
        if (!ctx->data_ids[i])
        {
            ctx->breakpoints[i].verified = false;
            ctx->breakpoints[i].message = strdup("Missing dataId");
            continue;
        }

        // A watch stops at every access of its kind. What it cannot do is refused, not dropped
        // in silence.
        const char *const wanted = ctx->access_types[i];
        if ((ctx->conditions && ctx->conditions[i] && ctx->conditions[i][0]) ||
            (ctx->hit_conditions && ctx->hit_conditions[i] && ctx->hit_conditions[i][0]))
        {
            ctx->breakpoints[i].verified = false;
            ctx->breakpoints[i].message =
                strdup("A watch on memory cannot have a condition or a hit condition");
            continue;
        }
        if (wanted && strcmp(wanted, "read") != 0 && strcmp(wanted, "write") != 0 &&
            strcmp(wanted, "readWrite") != 0)
        {
            ctx->breakpoints[i].verified = false;
            ctx->breakpoints[i].message = strdup("The access type is read, write or readWrite");
            continue;
        }

        // Parse dataId: "V:000040", "P:000040", "I:000040", "D:000040"
        // Optional @PIL suffix: "V:000040@1", "I:135140@0"
        bool is_physical = false;
        WatchpointSpace wp_space = WATCH_SPACE_ANY;
        const char *addr_str = ctx->data_ids[i];

        if (addr_str[0] == 'P' && addr_str[1] == ':')
        {
            is_physical = true;
            addr_str += 2;
        }
        else if (addr_str[0] == 'I' && addr_str[1] == ':')
        {
            wp_space = WATCH_SPACE_ISPACE;
            addr_str += 2;
        }
        else if (addr_str[0] == 'D' && addr_str[1] == ':')
        {
            wp_space = WATCH_SPACE_DSPACE;
            addr_str += 2;
        }
        else if (addr_str[0] == 'V' && addr_str[1] == ':')
        {
            addr_str += 2;
        }

        char *endptr = NULL;
        unsigned long val = strtoul(addr_str, &endptr, 8); // octal
        if (!endptr || endptr == addr_str)
        {
            ctx->breakpoints[i].verified = false;
            ctx->breakpoints[i].message = strdup("Invalid dataId format");
            continue;
        }

        // Parse optional @PIL suffix
        int8_t wp_pil = -1;
        if (endptr && *endptr == '@')
        {
            int p = (int)strtol(endptr + 1, NULL, 10);
            if (p >= 0 && p <= 15)
            {
                wp_pil = (int8_t)p;
            }
        }

        // Determine watchpoint type from accessType string
        WatchpointType wp_type = WATCH_WRITE; // default
        if (ctx->access_types[i])
        {
            if (strcmp(ctx->access_types[i], "read") == 0)
            {
                wp_type = WATCH_READ;
            }
            else if (strcmp(ctx->access_types[i], "readWrite") == 0)
            {
                wp_type = WATCH_READWRITE;
            }
        }

        int result;
        if (is_physical)
        {
            result = bkpt_phys_watchpoint_add((uint32_t)val, wp_type, wp_pil);
        }
        else
        {
            result = bkpt_watchpoint_add((uint16_t)(val & 0xFFFF), wp_type, wp_space, wp_pil);
        }

        if (result < 0)
        {
            ctx->breakpoints[i].verified = false;
            ctx->breakpoints[i].message = strdup("Failed to add watchpoint (limit reached?)");
        }
        else
        {
            ctx->breakpoints[i].verified = true;

            const char *type_str = "write";
            if (wp_type == WATCH_READ)
            {
                type_str = "read";
            }
            else if (wp_type == WATCH_READWRITE)
            {
                type_str = "readWrite";
            }

            const char *space = is_physical ? "physical" : "virtual";
            char msg[256];
            snprintf(msg, sizeof(msg), "Watchpoint set at %s address %06lo (access: %s)\n", space,
                     val, type_str);
            dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE, msg);
        }
    }

    char output_msg[256];
    snprintf(output_msg, sizeof(output_msg), "Set %d data breakpoints (watchpoints)\n", count);
    dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE, output_msg);

    return 0;
}

static void free_symbol_table(void)
{
    if (s_symbol_tables.symbol_table_map)
    {
        symbols_free(s_symbol_tables.symbol_table_map);
        s_symbol_tables.symbol_table_map = NULL;
    }

    if (s_symbol_tables.symbol_table_aout)
    {
        symbols_free(s_symbol_tables.symbol_table_aout);
        s_symbol_tables.symbol_table_aout = NULL;
    }

    if (s_symbol_tables.symbol_table_stabs)
    {
        symbols_free(s_symbol_tables.symbol_table_stabs);
        s_symbol_tables.symbol_table_stabs = NULL;
    }

    if (s_symbol_tables.debug_info)
    {
        symbols_debug_info_free(s_symbol_tables.debug_info);
        s_symbol_tables.debug_info = NULL;
    }
}

/**
 * @brief Initialize symbol table support for the debugger
 *
 * This function loads symbols from a specified file, trying all supported formats:
 * 1. Map file format
 * 2. a.out binary format
 * 3. STABS .s file format
 *
 * @param filename Path to the symbol file
 * @return int 0 on success, non-zero on failure
 */

static int init_symbol_support(const char *filename, SymbolType symbol_type)
{
    if (!filename)
    {
        return -1;
    }

    // Allocate symbol table if it doesn't exist
    if (s_symbol_tables.symbol_table_map == NULL)
    {
        s_symbol_tables.symbol_table_map = symbols_create();
    }

    if (s_symbol_tables.symbol_table_aout == NULL)
    {
        s_symbol_tables.symbol_table_aout = symbols_create();
    }

    if (s_symbol_tables.symbol_table_stabs == NULL)
    {
        s_symbol_tables.symbol_table_stabs = symbols_create();
    }

    if (s_symbol_tables.symbol_table_map == NULL || s_symbol_tables.symbol_table_aout == NULL ||
        s_symbol_tables.symbol_table_stabs == NULL)
    {
        LOG(LOG_CAT_DAP, LOG_ERROR, "Error: Failed to create symbol table\n");
        free_symbol_table();
        return -1;
    }

    // Try loading symbols from the file in different formats
    bool result = false;

    switch (symbol_type)
    {
    case SYMBOL_TYPE_MAP:
        result = symbols_load_map(s_symbol_tables.symbol_table_map, filename);
        break;

    case SYMBOL_TYPE_AOUT:
        result = symbols_load_aout(s_symbol_tables.symbol_table_aout, filename);
        break;

    case SYMBOL_TYPE_STABS:
        result = symbols_load_stabs(s_symbol_tables.symbol_table_stabs, filename);
        break;
    default:
        LOG(LOG_CAT_DAP, LOG_ERROR, "Error: Unsupported symbol type: %d\n", symbol_type);
        return -1;
    }

    if (result)
    {
        LOG(LOG_CAT_DAP, LOG_INFO, "Loaded symbols from %s\n", filename);
        return 0;
    }

    return -1;
}

/**
 * @brief Load the symbols of a debug session: the map file of the launch or attach request,
 *        the a.out program itself, or a STABS .s file beside the program.
 * @param server The DAP server instance (map_path from the request)
 * @param program_path The program of a launch; NULL for an attach without one
 * @param is_aout true when program_path is an a.out file
 * @note Runs while the CPU thread is paused (libdap calls launch and attach between
 *       cmd_wait_for_debugger and cmd_release_debugger): the CPU thread reads these tables.
 */
static void load_session_symbols(DAPServer *server, const char *program_path, bool is_aout)
{
    const char *map_path = server->debugger_state.map_path;
    bool symbols_loaded = false;

    // Clear old symbols and source references
    free_symbol_table();
    free_source_references();
    // Load symbols !!

    if (map_path)
    {
        LOG(LOG_CAT_DAP, LOG_DEBUG, "Attempting to load symbols from map file: %s\n", map_path);
        dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE,
                                        "Loading symbols from map file...\n");

        if (init_symbol_support(map_path, SYMBOL_TYPE_MAP) == 0)
        {
            symbols_loaded = true;

            // Send a detailed message about the symbols
            char message[256];
            snprintf(message, sizeof(message), "Successfully loaded symbols from map file: %s\n",
                     map_path);
            dap_server_send_output_category(server, DAP_OUTPUT_IMPORTANT, message);

            // Try to load extended C debug info (FUNC/PARAM/LOCAL) from same srcmap
            s_symbol_tables.debug_info = symbols_debug_info_create();
            if (s_symbol_tables.debug_info &&
                symbols_load_srcmap_debug(s_symbol_tables.debug_info, map_path))
            {
                snprintf(message, sizeof(message), "Loaded C debug info: %d functions\n",
                         s_symbol_tables.debug_info->function_count);
                dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE, message);
            }
            else if (s_symbol_tables.debug_info)
            {
                // The map holds no FUNC lines (an assembly or NPL program, or a
                // .srcmap from mac -S), so there is no C debug info. An empty
                // table here makes cmd_stack_trace treat every PC as outside all C
                // functions and leave the frame's source and line blank.
                symbols_debug_info_free(s_symbol_tables.debug_info);
                s_symbol_tables.debug_info = NULL;
            }
        }
    }

    // If we have a valid a.out file, try to update symbols from it
    if (program_path && is_aout)
    {
        LOG(LOG_CAT_DAP, LOG_DEBUG, "Attempting to load symbols from program binary: %s\n",
            program_path);
        dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE,
                                        "Loading symbols from program binary...\n");

        if (init_symbol_support(program_path, SYMBOL_TYPE_AOUT) == 0)
        {
            symbols_loaded = true;

            // Send a detailed message about the symbols
            char message[256];
            snprintf(message, sizeof(message), "Successfully loaded symbols from binary: %s\n",
                     program_path);
            dap_server_send_output_category(server, DAP_OUTPUT_IMPORTANT, message);
        }
    }

    // Check for potential STABS file (look for .s file with same base name as program)
    if (!symbols_loaded && program_path)
    {
        char stabs_path[600] = {0};

        // Get base program name without extension
        const char *program_basename = strrchr(program_path, '/');
        if (program_basename)
        {
            program_basename++; // Skip the slash
        }
        else
        {
            program_basename = program_path;
        }

        // Find extension
        const char *extension = strrchr(program_basename, '.');
        if (extension)
        {
            // Take only the base name
            size_t base_len = extension - program_basename;
            char base_name[256] = {0};
            snprintf(base_name, sizeof(base_name), "%.*s", (int)(base_len < 255 ? base_len : 255),
                     program_basename);

            // Create potential STABS file path (same directory, .s extension)
            char dir_path[256] = {0};
            if (program_basename > program_path)
            {
                // Copy directory part
                size_t dir_len = program_basename - program_path - 1; // -1 to exclude the slash
                snprintf(dir_path, sizeof(dir_path), "%.*s", (int)(dir_len < 255 ? dir_len : 255),
                         program_path);
            }

            // Construct full STABS path
            if (dir_path[0])
            {
                snprintf(stabs_path, sizeof(stabs_path), "%s/%s.s", dir_path, base_name);
            }
            else
            {
                snprintf(stabs_path, sizeof(stabs_path), "%s.s", base_name);
            }

            // Try to load STABS file
            LOG(LOG_CAT_DAP, LOG_DEBUG, "Attempting to load symbols from STABS file: %s\n",
                stabs_path);
            dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE,
                                            "Looking for STABS debug file...\n");

            // Check if file exists before trying to load
            FILE *f = fopen(stabs_path, "r");
            if (f)
            {
                fclose(f);

                dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE,
                                                "Found STABS file, loading symbols...\n");

                if (init_symbol_support(stabs_path, SYMBOL_TYPE_STABS) == 0)
                {
                    symbols_loaded = true;

                    // Send a detailed message about the symbols
                    char message[1024];
                    snprintf(message, sizeof(message),
                             "Successfully loaded symbols from STABS: %s\n", stabs_path);
                    dap_server_send_output_category(server, DAP_OUTPUT_IMPORTANT, message);
                }
            }
            else
            {
                dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE,
                                                "No STABS debug file found\n");
            }
        }
    }

    // If no symbols loaded from any source, warn the user
    if (!symbols_loaded)
    {
        dap_server_send_output_category(
            server, DAP_OUTPUT_STDERR,
            "Warning: No symbols loaded. Source level debugging may not work correctly.\n");
    }
}

/**
 * @brief Tie the user breakpoints to the program the launch or attach request names
 *        (programLevel, programContext, programFromFirstStop; see libdap DebuggerState)
 */
static void apply_session_program(DAPServer *server)
{
    int level = server->debugger_state.program_level;
    int64_t context = server->debugger_state.program_context;
    bkpt_program_set((int8_t)((level >= 0 && level <= 15) ? level : -1),
                     (int32_t)((context >= 0 && context <= 0xFFFF) ? context : -1),
                     server->debugger_state.program_from_first_stop);
}

/**
 * @brief Handle the attach request from DAP: load the map file it names and tie the
 *        breakpoints to the program it names. The machine keeps running as it is; nothing is
 *        loaded into memory. A program that SINTRAN starts is attached to after the boot.
 * @param server The DAP server instance
 * @return 0
 */
static int cmd_attach_callback(DAPServer *server)
{
    if (!server)
    {
        return -1;
    }
    if (radix_from_session_argument(server) != 0)
    {
        return -1;
    }
#ifndef __EMSCRIPTEN__
    DebuggerProgram p;
    char why[640] = "";
    pthread_mutex_lock(&s_programs_lock);
    const int chosen = program_choose(server->debugger_state.program_context, &p, why, sizeof why);
    Nd100Cpu *const old = s_attached.cpu;
    const bool old_runs = old && !s_attached.stop_text;
    pthread_mutex_unlock(&s_programs_lock);
    if (chosen == 0)
    {
        dap_server_send_output_category(server, DAP_OUTPUT_STDERR, why);
        return -1;
    }
    if (chosen == 1)
    {
        if (old != p.cpu)
        {
            if (old_runs)
            {
                /* held while its breakpoints go; then it goes on as it was, without the debugger */
                Nd100Cpu *const before = cpu_bind(old);
                const bool left =
                    cmd_wait_for_debugger(server) == 0 || cpu_get_run_mode() == CPU_SHUTDOWN;
                if (left)
                {
                    nd_atomic_store_bool(&old->debugger_attached, false);
                    leave_program();
                    cpu_set_stop_reason(STOP_REASON_NONE);
                    cmd_release_debugger(server);
                }
                (void)cpu_bind(before);
                if (!left)
                {
                    dap_server_send_output_category(
                        server, DAP_OUTPUT_STDERR,
                        "The program the debugger is on does not stop: it is in a monitor call\n");
                    return -1;
                }
            }
            else
            {
                leave_program();
            }
            pthread_mutex_lock(&s_programs_lock);
            s_attached = p;
            pthread_mutex_unlock(&s_programs_lock);
        }
        (void)cpu_bind(p.cpu);
        load_session_symbols(server, NULL, false);
        bkpt_program_set(-1, -1, false); /* the program is its CPU */
        s_attached_now = true;
        cpu_calls_reset(false); /* it has run without being followed */
        s_dump_stop_pending = p.stop_text != NULL;
        if (p.stop_text)
        {
            debugger_build_stack_trace(gPC, 0); /* the frame of the stop */
        }
        else
        {
            nd_atomic_store_bool(&p.cpu->debugger_attached, true);
        }
        server->attached = true;
        return 0;
    }
#endif
    load_session_symbols(server, NULL, false);
    apply_session_program(server);
    // The machine goes on as it was; the client's view follows it. The request holds the CPU, which is
    // not a stop: the run mode is what the machine does without it.
    server->debugger_state.has_stopped = cpu_get_run_mode() != CPU_RUNNING;
    return 0;
}

/// @brief Let the program of a launch run, and tell the client that its thread has started
static void start_launched_program(DAPServer *server)
{
    s_start_held = false;
    dap_server_send_thread_event(server, "started", 1);
    cpu_set_run_mode(CPU_RUNNING);
}

/**
 * @brief Handle the launch request from DAP
 *
 * This function initializes the debugger environment for the specified program:
 * 1. Sets up necessary debugger state with program and source information
 * 2. Initializes execution context and resets debugger state
 * 3. Loads symbol information if map file is provided
 * 4. Sends appropriate events to the client
 *
 * @param server The DAP server instance
 * @return int 0 on success, non-zero on failure
 */
static int cmd_launch_callback(DAPServer *server)
{
    if (dump_refuses(server))
    {
        return -1;
    }
    if (!server)
    {
        return -1;
    }

    LOG(LOG_CAT_DAP, LOG_DEBUG, "Launch command received\n");
    s_start_held = false;
    s_program_loaded = false;
    if (radix_from_session_argument(server) != 0)
    {
        return -1;
    }

    // Extract launch parameters from debugger state
    const char *program_path = server->debugger_state.program_path;
    const char *source_path = server->debugger_state.source_path;
    const char *map_path = server->debugger_state.map_path;
    bool stop_at_entry = server->debugger_state.stop_at_entry;
    bool no_debug = server->debugger_state.no_debug;

    // Log command line arguments if provided
    char **args = server->debugger_state.args;
    int args_count = server->debugger_state.args_count;

    if (!program_path)
    {
        LOG(LOG_CAT_DAP, LOG_ERROR, "Error: Missing program path in debugger state\n");
        return -1;
    }

    LOG(LOG_CAT_DAP, LOG_DEBUG, "Launching program: %s\n", program_path ? program_path : "(null)");
    LOG(LOG_CAT_DAP, LOG_DEBUG, "Source path: %s\n", source_path ? source_path : "(not specified)");
    LOG(LOG_CAT_DAP, LOG_DEBUG, "Map file: %s\n", map_path ? map_path : "(not specified)");
    LOG(LOG_CAT_DAP, LOG_DEBUG, "Stop at entry: %s\n", stop_at_entry ? "yes" : "no");
    LOG(LOG_CAT_DAP, LOG_DEBUG, "No debug: %s\n", no_debug ? "yes" : "no");

    // Log command line arguments if present
    if (args && args_count > 0)
    {
        char arg_log[1024] = "Command line arguments:";
        size_t log_pos = strlen(arg_log);

        for (int i = 0; i < args_count && i < 10; i++)
        { // Limit to 10 args in log
            if (args[i])
            {
                int written =
                    snprintf(arg_log + log_pos, sizeof(arg_log) - log_pos, " '%s'", args[i]);
                if (written > 0)
                {
                    log_pos += written;
                }
            }
        }

        if (args_count > 10)
        {
            snprintf(arg_log + log_pos, sizeof(arg_log) - log_pos, " ... (%d more)",
                     args_count - 10);
        }

        LOG(LOG_CAT_DAP, LOG_DEBUG, "%s\n", arg_log);
    }

    // Reset CPU state to appropriate values
    // In a real debugger, this would be where we would initialize the CPU
    // with the program's binary data

    // Set debugger state
    server->is_running = true;
    server->attached = true;
    server->debugger_state.has_stopped = true;
    server->debugger_state.current_thread_id = 1; // make sure we have a thread id

    server->debugger_state.source_line = 1;   // Start at line 1
    server->debugger_state.source_column = 1; // Start at column 1

    // Load program - only if it's a valid a.out binary.
    // For other boot types (floppy, smd, bpun) the emulator was already
    // booted via the command line before the debugger connected.
    bool is_aout = false;
    if (program_path)
    {
        FILE *probe = fopen(program_path, "rb");
        if (probe)
        {
            aout_header_t probe_hdr;
            if (load_header(probe, &probe_hdr, false) == 0)
            {
                switch (probe_hdr.a_magic)
                {
                case A_MAGIC1:
                case A_MAGIC2:
                case A_MAGIC3:
                case A_MAGIC4:
                case A_MAGIC5:
                case A_MAGIC6:
                    is_aout = true;
                    break;
                default:
                    break;
                }
            }
            fclose(probe);
        }

        if (is_aout)
        {
            LOG(LOG_CAT_DAP, LOG_DEBUG, "Attempting to load a.out program: %s\n", program_path);
            dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE,
                                            "Loading a.out program...\n");
            if (machine_program_load(BOOT_AOUT, 0, program_path, true,
                                     (uint16_t)server->debugger_state.text_start, false) < 0)
            {
                dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE,
                                                "Loading the a.out program failed.\n");
                return -1;
            }
            gPC = g_start_addr;
            cpu_calls_reset(true);
            s_program_loaded = true;
        }
        else
        {
            LOG(LOG_CAT_DAP, LOG_DEBUG,
                "Program file is not a.out format (skipping load, using existing boot): %s\n",
                program_path);
            dap_server_send_output_category(
                server, DAP_OUTPUT_CONSOLE,
                "Program is not a.out format - attaching to running system.\n");
        }
    }

    load_session_symbols(server, program_path, is_aout);
    apply_session_program(server);

    // Update the server's program counter from the CPU
    server->debugger_state.program_counter = gPC;

    // Create initial stack trace
    debugger_build_stack_trace(gPC, 0);

    // If we have symbols, try to map initial PC to a source line
    int line = symbols_get_line(s_symbol_tables.symbol_table_map, gPC);
    const char *file = symbols_get_file(s_symbol_tables.symbol_table_map, gPC);

    if (line > 0 && file)
    {
        server->debugger_state.source_line = line;
        // Show initial source mapping
        char message[256];
        snprintf(message, sizeof(message), "Initial PC %06o mapped to %s:%d\n", gPC, file, line);
        dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE, message);
    }

    // Send process event to indicate execution started
    dap_server_send_process_event(server, program_path, 1, true, "launch");

    // Output a confirmation message to the debug console
    char message[256];
    snprintf(message, sizeof(message), "Launched program: %s\n", program_path);
    dap_server_send_output_category(server, DAP_OUTPUT_CONSOLE, message);

    // Send stopped event if stopAtEntry is true
    if (stop_at_entry)
    {
        // The server sends it when the request is answered, once (entry_stop_pending); a stop reason
        // here as well, or an event sent from here, gave the client the same stop three times.
        LOG(LOG_CAT_DAP, LOG_DEBUG, "Stopped at entry point\n");
        cpu_set_run_mode(CPU_PAUSED);
        cpu_set_stop_reason(STOP_REASON_NONE);
        server->entry_stop_pending = true;
    }
    else
    {
        cpu_set_stop_reason(STOP_REASON_NONE);
        if (server->debugger_state.configuration_done ||
            (!is_aout && cpu_get_run_mode() == CPU_RUNNING))
        {
            start_launched_program(server);
        }
        else
        {
            // Not before the client has sent its breakpoints: configurationDone starts it.
            cpu_set_run_mode(CPU_PAUSED);
            s_start_held = true;
        }
        // Keep libdap's view in sync with the CPU: attach set has_stopped=true,
        // and only 'continue' clears it. Launching without stop-on-entry leaves
        // the CPU genuinely running, so clear it here too -- otherwise a later
        // 'pause' is rejected by handle_pause() as "Debugger already paused",
        // surfacing to the client as a generic "Unknown error".
        server->debugger_state.has_stopped = false;
    }

    return 0; // Return success to ensure the response is properly set
}

static int cmd_configuration_done(DAPServer *server)
{
    LOG(LOG_CAT_DAP, LOG_DEBUG, "Configuration done command received\n");
    /* one line on standard error that a script can wait for: the client has set its breakpoints
     * (nd-lang tools/oracle/planc100-oracle.sh starts the program only after it) */
    fprintf(stderr, "nd100x: debug client configured\n");
    fflush(stderr);

    // Send the response
    server->debugger_state.configuration_done = true;

    if (s_start_held && cpu_bound())
    {
        start_launched_program(server); // the launch has waited for this
    }
    return 0;
}

/// @brief Handle the pause request from DAP
/// @param server The DAP server instance
/// @return 0 if successful, -1 if error
static int cmd_pause(DAPServer *server)
{
    if (dump_refuses(server))
    {
        return -1;
    }
    s_line_step.active = false; // a pause ends a source-line step, which would otherwise start the CPU again
    // Request the CPU to pause (same mechanism as cmd_wait_for_debugger)
    int rc = cmd_wait_for_debugger(server);
    if (rc == 0)
    {
        // The CPU is held: a step that was running is over, its temporary breakpoints go
        bkpt_step_end();
        // The same when it had just ended and is not told of yet: the pause is the stop to report.
        if (cpu_get_stop_reason() == STOP_REASON_STEP)
        {
            cpu_set_stop_reason(STOP_REASON_NONE);
        }
        s_start_held = false; // a launched program that had not started: "continue" starts it now
        // Any later request ends with the release of the CPU (cmd_release_debugger): the pause must
        // be the CPU's own state, or the first stackTrace after it would let the program run on.
        if (cpu_get_run_mode() == CPU_RUNNING)
        {
            cpu_set_run_mode(CPU_PAUSED);
        }
    }
    return rc;
}

/// @brief Handle the restart request from DAP
/// @param server The DAP server instance
/// @return 0 if successful, -1 if error
/// @details This function handles the restart request from DAP.
/// It sends a response to the client with success=true.
static int cmd_restart(DAPServer *server)
{
    if (dump_refuses(server))
    {
        return -1;
    }
    LOG(LOG_CAT_DAP, LOG_DEBUG, "Restart command received\n");

    // Asked before the reset: that clears the memory, and a booted system would be gone with
    // nothing to load again.
    if (!s_program_loaded)
    {
        return dap_server_refuse(server,
                                 "Only a program that was loaded by a launch request can be "
                                 "restarted");
    }

    // The response is the server's (handle_restart). The breakpoints stay: the client does not send
    // them again after a restart. Only a step that was running is over.
    s_line_step.active = false;
    bkpt_step_end();
    memset(&s_stack_trace, 0, sizeof s_stack_trace);

    // Reset CPU state
    cpu_reset();

    // Call launch callback to restart the program
    return cmd_launch_callback(server);

    return 0;
}

/// @brief Handle the disconnect request from DAP
/// @param server The DAP server instance
/// @return 0 if successful, -1 if error
/// @details This function handles the disconnect request from DAP.
/// It sends an exited event to the client, a terminated event to the client,
/// and a response to the client.
static int cmd_disconnect(DAPServer *server)
{
    LOG(LOG_CAT_DAP, LOG_DEBUG, "Disconnect command received\n");

    // The response is the server's (handle_disconnect); one sent from here was a second one.
    tell_end(server, 0, true);
    s_start_held = false;

#ifndef __EMSCRIPTEN__
    // the next client is served, also on the booted machine (BUGS D1)
    s_client_left = true;
#endif
    if (nothing_runs())
    {
        // no program here that runs
    }
    else if (server->current_command.context.disconnect.terminate_debuggee)
    {
        // Kill your process/emulator/thread safely
        cpu_set_run_mode(CPU_SHUTDOWN);
    }
    else if (cpu_get_run_mode() == CPU_STOPPED && cpu_start_is_held())
    {
        // A program the shell holds at its start was not started by this client: it stays held.
    }
    else
    {
        // Detach: the DAP spec says a disconnect WITHOUT terminateDebuggee
        // leaves the debuggee running. CPU_STOPPED is wrong here - the main
        // loop escalates it to CPU_SHUTDOWN (cpu.c "WAS STOPPED, SHUTTING
        // DOWN"), so every client disconnect killed the emulator even when
        // the client asked terminateDebuggee=false. Resume instead; a new
        // client can re-attach later.
        cpu_set_run_mode(CPU_RUNNING);
    }

    return 0;
}

/// @brief Handle the terminate request from DAP

/// @param server The DAP server instance
/// @return 0 if successful, -1 if error
/// @details This function handles the terminate request from DAP.
/// It sends a response to the client with success=true.
/// Please stop the debuggee, but don't tear down the debug session completely yet.
static int cmd_terminate(DAPServer *server)
{
    LOG(LOG_CAT_DAP, LOG_DEBUG, "Terminate command received\n");

    // The response and the terminated event are the server's (handle_terminate).
    tell_end(server, 0, false);
    s_start_held = false;

    // DAP Adapter should now
    // 1. Stop/kill the emulator or target process
    // 2. Free any target-specific resources (RAM, CPU, threads, memory mappings, file handles...)
    // Here we do:
    // Set the CPU run mode to paused
    if (!nothing_runs())
    {
        cpu_set_run_mode(CPU_PAUSED);
    }
    return 0;
}

/// @brief DAP command to set a variable value (register or C local)
/// @param server
/// @return
static int cmd_set_variable(DAPServer *server)
{
    if (dump_refuses(server))
    {
        return -1;
    }
    int ref = server->current_command.context.set_variable.variables_reference;
    const char *name = server->current_command.context.set_variable.name;
    const char *value_str = server->current_command.context.set_variable.value;

    if (!name || !value_str)
    {
        return -1;
    }

    /* Parse the value - the forms num_parse reads (B suffix octal, H suffix hex, ...) */
    unsigned long val;
    if (num_parse(value_str, &val) != 0)
    {
        return -1;
    }

    uint16_t word = (uint16_t)(val & 0xFFFF);

    /* Registers scope */
    if (ref == SCOPE_ID_REGISTERS)
    {
        if (strcmp(name, "A") == 0)
        {
            gA = word;
        }
        else if (strcmp(name, "B") == 0)
        {
            gB = word;
        }
        else if (strcmp(name, "D") == 0)
        {
            gD = word;
        }
        else if (strcmp(name, "T") == 0)
        {
            gT = word;
        }
        else if (strcmp(name, "X") == 0)
        {
            gX = word;
        }
        else if (strcmp(name, "L") == 0)
        {
            gL = word;
        }
        else if (strcmp(name, "P") == 0)
        {
            gPC = word;
        }
        else
        {
            return -1;
        }

        /* The new value in the radix */
        char buf[24];
        num_text(buf, sizeof buf, word, 16, false);
        server->current_command.context.set_variable.new_value = strdup(buf);
        server->current_command.context.set_variable.type = strdup("integer");
        return 0;
    }

    /* Locals scope - write to memory via B-register offset */
    if (ref == SCOPE_ID_LOCALS && s_symbol_tables.debug_info)
    {
        symbol_function_t *fn = symbols_find_function_at(s_symbol_tables.debug_info, gPC);
        if (fn)
        {
            int var_count;
            symbol_variable_t *vars = symbols_get_variables(fn, &var_count);
            for (int i = 0; i < var_count; i++)
            {
                if (strcmp(vars[i].name, name) == 0)
                {
                    uint16_t addr = gB + vars[i].offset;
                    // Trap-free debugger write (see dbg_write_data): a plain
                    // WriteVirtualMemory() would raise an emulated MPV/PF and
                    // longjmp() out of this DAP handler on a bad address.
                    dbg_write_data(addr, word);
                    char buf[24];
                    num_text(buf, sizeof buf, word, 16, true);
                    server->current_command.context.set_variable.new_value = strdup(buf);
                    server->current_command.context.set_variable.type = strdup(vars[i].type_name);
                    return 0;
                }
            }
        }
    }

    return -1;
}

/// @brief DAP command to evaluate an expression
/// @param server
/// @return
static int cmd_evaluate_in_radix(DAPServer *server);

/* The debug-console command "radix" (report) or "radix octal|decimal|hex" (switch). Only from
 * the debug console (context "repl"), so a program variable named RADIX still evaluates in a
 * watch. Returns 1 when expr was the command (the result is set), 0 when it was not. */
static int radix_console_command(DAPServer *server, const char *expr)
{
    const char *ctx = server->current_command.context.evaluate.context;
    if (!ctx || strcmp(ctx, "repl") != 0 || strncasecmp(expr, "radix", 5) != 0 ||
        (expr[5] != '\0' && expr[5] != ' '))
    {
        return 0;
    }
    const char *w = expr + 5;
    while (*w == ' ')
    {
        w++;
    }
    char buf[96];
    if (*w == '\0')
    {
        snprintf(buf, sizeof buf, "radix %s", radix_word(s_radix));
    }
    else
    {
        dbg_radix r;
        if (radix_from_word(w, &r) != 0)
        {
            snprintf(buf, sizeof buf, "Error: radix is octal, decimal or hex, not '%.40s'", w);
            server->current_command.context.evaluate.result = strdup(buf);
            server->current_command.context.evaluate.type = strdup("error");
            return 1;
        }
        s_radix = r;
        snprintf(buf, sizeof buf, "radix %s", radix_word(s_radix));
        radix_send_invalidated(server);
    }
    server->current_command.context.evaluate.result = strdup(buf);
    server->current_command.context.evaluate.type = strdup("string");
    return 1;
}

/* The debug-console command "floattrace FILE" (log every float instruction to FILE, see
 * cpu_trace_float_set) or "floattrace off". Only from the debug console (context "repl"), and
 * only while the CPU is stopped: the CPU thread writes the log, so the file must not be opened
 * or closed under it. Returns 1 when expr was the command (the result is set), 0 when not. */
static int floattrace_console_command(DAPServer *server, const char *expr)
{
    const char *ctx = server->current_command.context.evaluate.context;
    if (!ctx || strcmp(ctx, "repl") != 0 || strncasecmp(expr, "floattrace", 10) != 0 ||
        (expr[10] != '\0' && expr[10] != ' '))
    {
        return 0;
    }
    const char *w = expr + 10;
    while (*w == ' ')
    {
        w++;
    }
    char buf[320];
    if (*w == '\0')
    {
        snprintf(buf, sizeof buf, "Error: floattrace FILE or floattrace off");
    }
    else if (cpu_get_run_mode() == CPU_RUNNING)
    {
        snprintf(buf, sizeof buf, "Error: pause the CPU first (floattrace switches only while stopped)");
    }
    else if (strcasecmp(w, "off") == 0)
    {
        cpu_trace_float_close();
        snprintf(buf, sizeof buf, "floattrace off");
    }
    else if (cpu_trace_float_set(w) != 0)
    {
        snprintf(buf, sizeof buf, "Error: cannot open %.200s", w);
    }
    else
    {
        snprintf(buf, sizeof buf, "floattrace to %.200s", w);
    }
    server->current_command.context.evaluate.result = strdup(buf);
    server->current_command.context.evaluate.type = strdup(buf[0] == 'E' ? "error" : "string");
    return 1;
}

/* evaluate: in hex when the request has format {"hex": true}, else in the session's radix */
static int cmd_evaluate(DAPServer *server)
{
    const char *expr = server->current_command.context.evaluate.expression;
    if (expr && radix_console_command(server, expr))
    {
        return 0;
    }
    if (expr && floattrace_console_command(server, expr))
    {
        return 0;
    }
    s_radix_override = server->current_command.context.evaluate.format_options.hex
                           ? (int)DBG_RADIX_HEX
                           : -1;
    int r = cmd_evaluate_in_radix(server);
    s_radix_override = -1;
    return r;
}

/* setRadix (custom request): {"radix": "octal" | "decimal" | "hex"} */
static int cmd_set_radix(DAPServer *server)
{
    dbg_radix r;
    if (radix_from_word(server->current_command.context.set_radix.radix, &r) != 0)
    {
        return -1;
    }
    s_radix = r;
    radix_send_invalidated(server);
    return 0;
}

/* The "radix" argument of a launch or attach; "" keeps the radix. Returns -1 for an unknown
 * word, which fails the request (said on the console). */
static int radix_from_session_argument(DAPServer *server)
{
    if (server->radix_argument[0] == '\0')
    {
        return 0;
    }
    dbg_radix r;
    if (radix_from_word(server->radix_argument, &r) != 0)
    {
        char msg[96];
        snprintf(msg, sizeof msg, "radix is octal, decimal or hex, not '%.40s'\n",
                 server->radix_argument);
        dap_server_send_output_category(server, DAP_OUTPUT_STDERR, msg);
        return -1;
    }
    s_radix = r;
    return 0;
}

static int cmd_evaluate_in_radix(DAPServer *server)
{
    const char *expr = server->current_command.context.evaluate.expression;
    if (!expr)
    {
        return -1;
    }

    const char *err = NULL;
    uint16_t val = expr_eval_value(expr, &err);

    if (err)
    {
        /* Return the error as the result string */
        char buf[128];
        snprintf(buf, sizeof(buf), "Error: %s", err);
        server->current_command.context.evaluate.result = strdup(buf);
        server->current_command.context.evaluate.type = strdup("error");
        return 0;
    }

    /* The result in the radix */
    char buf[64];
    num_text(buf, sizeof buf, val, 16, false);
    server->current_command.context.evaluate.result = strdup(buf);
    server->current_command.context.evaluate.type = strdup("integer");
    server->current_command.context.evaluate.memory_reference = val;
    return 0;
}

/// @brief DAP command to set function breakpoints by name
/// @param server
/// @return
static int cmd_set_function_breakpoints(DAPServer *server)
{
    int count = server->current_command.context.function_breakpoint.count;

    /* Clear existing function breakpoints only, preserve source/instruction/data BPs */
    bkpt_manager_clear_type(BP_TYPE_FUNCTION);

    /* Allocate result array */
    DAPBreakpoint *results = calloc(count, sizeof(DAPBreakpoint));
    if (!results && count > 0)
    {
        server->current_command.context.function_breakpoint.breakpoints = NULL;
        server->current_command.context.function_breakpoint.breakpoint_count = 0;
        return -1;
    }
    server->current_command.context.function_breakpoint.breakpoints = results;
    server->current_command.context.function_breakpoint.breakpoint_count = count;

    if (dump_refuses_breakpoints(results, count))
    {
        return 0;
    }

    for (int i = 0; i < count; i++)
    {
        const char *fname = server->current_command.context.function_breakpoint.names[i];
        results[i].id = i + 1;
        results[i].verified = false;

        if (!fname)
        {
            continue;
        }

        /* Look up function name in debug_info */
        if (s_symbol_tables.debug_info)
        {
            for (int f = 0; f < s_symbol_tables.debug_info->function_count; f++)
            {
                symbol_function_t *fn = &s_symbol_tables.debug_info->functions[f];
                if (fn->name && strcmp(fn->name, fname) == 0)
                {
                    uint16_t addr = fn->start_address;
                    const char *cond =
                        server->current_command.context.function_breakpoint.conditions
                            ? server->current_command.context.function_breakpoint.conditions[i]
                            : NULL;
                    const char *hit_cond =
                        server->current_command.context.function_breakpoint.hit_conditions
                            ? server->current_command.context.function_breakpoint.hit_conditions[i]
                            : NULL;
                    results[i].line = addr;
                    if (conditions_are_good(&results[i], cond, hit_cond))
                    {
                        bkpt_manager_add(addr, BP_TYPE_FUNCTION, cond, hit_cond, NULL);
                        results[i].verified = true;
                    }
                    break;
                }
            }
        }

        /* Also try symbol table label lookup */
        if (!results[i].verified && !results[i].message)
        {
            symbol_table_t *tables[] = {s_symbol_tables.symbol_table_stabs,
                                        s_symbol_tables.symbol_table_map,
                                        s_symbol_tables.symbol_table_aout};
            for (int t = 0; t < 3 && !results[i].verified; t++)
            {
                if (!tables[t])
                {
                    continue;
                }
                const symbol_entry_t *entry = symbols_lookup_by_name(tables[t], fname);
                if (entry)
                {
                    uint16_t addr = entry->address;
                    const char *cond =
                        server->current_command.context.function_breakpoint.conditions
                            ? server->current_command.context.function_breakpoint.conditions[i]
                            : NULL;
                    const char *hit_cond =
                        server->current_command.context.function_breakpoint.hit_conditions
                            ? server->current_command.context.function_breakpoint.hit_conditions[i]
                            : NULL;
                    results[i].line = addr;
                    if (!conditions_are_good(&results[i], cond, hit_cond))
                    {
                        break;
                    }
                    bkpt_manager_add(addr, BP_TYPE_FUNCTION, cond, hit_cond, NULL);
                    results[i].verified = true;
                }
            }
        }
    }

    return 0;
}

/// @brief DAP command to read memory
/// @param server
/// @return
static int cmd_read_memory(DAPServer *server)
{
    // Extract parameters from the command context
    uint32_t memory_reference = server->current_command.context.read_memory.memory_reference;
    uint32_t offset = server->current_command.context.read_memory.offset;
    size_t byte_count = server->current_command.context.read_memory.count;
    bool is_physical =
        (server->current_command.context.read_memory.address_space == DAP_DATA_BP_ADDR_PHYSICAL);

    uint32_t address = memory_reference + offset;

    server->current_command.context.read_memory.base64_data = NULL;
    server->current_command.context.read_memory.unreadable_bytes = byte_count;

    if (byte_count == 0)
    {
        server->current_command.context.read_memory.base64_data = strdup("");
        server->current_command.context.read_memory.unreadable_bytes = 0;
        return 0;
    }

    // read memory from memory_reference + offset, count bytes
    uint8_t *data = (uint8_t *)malloc(byte_count);
    if (!data)
    {
        return 0;
    }

    memset(data, 0, byte_count);

    // Address space selection with optional PIL override:
    //   physical - bypass MMU entirely (PIL ignored)
    //   ispace   - I-space via PT field of PCR, optional PIL
    //   dspace   - D-space via APT field of PCR, optional PIL
    //   virtual  - default: ReadVirtualMemory with UseAPT=false
    DAPDataBreakpointAddressSpace as = server->current_command.context.read_memory.address_space;
    int8_t pil = server->current_command.context.read_memory.pil;

    // Only the bytes we actually managed to read are returned. A word that
    // cannot be translated (page not present, address outside installed
    // memory) ends the read - everything from there on is reported as
    // unreadable and is NOT included in the returned buffer. Handing back a
    // zero-filled buffer for those bytes would be indistinguishable from a
    // region of memory that genuinely contains zeroes.
    size_t bytes_read = 0;

    while (bytes_read < byte_count)
    {
        int word;
        if (is_physical)
        {
            word = Dbg_ReadPhysicalMemory(address);
        }
        else if (as == DAP_DATA_BP_ADDR_ISPACE)
        {
            word = Dbg_ReadVirtualMemoryISpace_PIL(address, pil);
        }
        else if (as == DAP_DATA_BP_ADDR_DSPACE)
        {
            word = Dbg_ReadVirtualMemoryDSpace_PIL(address, pil);
        }
        else
        {
            word = Dbg_ReadVirtualMemoryISpace_PIL(address, pil);
        }
        if (word == -1)
        {
            break;
        }

        data[bytes_read++] = (uint8_t)(word >> 8);
        if (bytes_read < byte_count)
        {
            data[bytes_read++] = (uint8_t)(word & 0xFF);
        }
        address++;
    }

    server->current_command.context.read_memory.unreadable_bytes = byte_count - bytes_read;

    // encode the readable part only to base64
    server->current_command.context.read_memory.base64_data = base64_encode(data, bytes_read);

    // free data
    free(data);

    // return success
    return 0;
}

/// @brief Decode base64 data into a byte buffer.
/// @param input Base64-encoded string
/// @param output Output buffer
/// @param max_output_len Maximum bytes to write
/// @return Number of bytes decoded
static int debugger_base64_decode(const char *input, uint8_t *output, int max_output_len)
{
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int input_len;
    int output_len = 0;
    int i = 0;

    if (!input || !output)
    {
        return 0;
    }
    input_len = strlen(input);

    while (i < input_len && output_len < max_output_len - 3)
    {
        int values[4] = {0};
        int valid = 0;
        for (int j = 0; j < 4 && i < input_len; j++, i++)
        {
            if (input[i] == '=')
            {
                values[j] = 0;
            }
            else
            {
                char *pos = strchr(b64, input[i]);
                if (pos)
                {
                    values[j] = pos - b64;
                    valid++;
                }
            }
        }
        if (valid >= 2)
        {
            output[output_len++] = (values[0] << 2) | (values[1] >> 4);
            if (valid >= 3 && output_len < max_output_len)
            {
                output[output_len++] = (values[1] << 4) | (values[2] >> 2);
            }
            if (valid >= 4 && output_len < max_output_len)
            {
                output[output_len++] = (values[2] << 6) | values[3];
            }
        }
    }
    return output_len;
}

/// @brief DAP command to write memory
/// @param server
/// @return
static int cmd_write_memory(DAPServer *server)
{
    if (dump_refuses(server))
    {
        return -1;
    }
    uint32_t memory_reference = server->current_command.context.write_memory.memory_reference;
    uint32_t offset = server->current_command.context.write_memory.offset;
    char *data_b64 = server->current_command.context.write_memory.data;

    server->current_command.context.write_memory.bytes_written = 0;

    if (!data_b64 || data_b64[0] == '\0')
    {
        return 0;
    }

    /* Decode base64 data */
    int max_bytes = strlen(data_b64); /* decoded is always smaller */
    uint8_t *buf = (uint8_t *)malloc(max_bytes);
    if (!buf)
    {
        return -1;
    }

    int byte_count = debugger_base64_decode(data_b64, buf, max_bytes);
    if (byte_count <= 0)
    {
        free(buf);
        return 0;
    }

    uint32_t addr = memory_reference + offset;
    int words_written = 0;
    DAPDataBreakpointAddressSpace as_w = server->current_command.context.write_memory.address_space;
    int8_t pil_w = server->current_command.context.write_memory.pil;

    /* Write word-by-word (ND-100 is word-addressed, 2 bytes per word) */
    for (int i = 0; i + 1 < byte_count; i += 2)
    {
        uint16_t word = ((uint16_t)buf[i] << 8) | buf[i + 1];
        if (as_w == DAP_DATA_BP_ADDR_PHYSICAL)
        {
            if (Dbg_WritePhysicalMemory(addr, word) < 0)
            {
                break;
            }
        }
        else if (as_w == DAP_DATA_BP_ADDR_ISPACE)
        {
            if (Dbg_WriteVirtualMemoryISpace_PIL(addr, word, pil_w) < 0)
            {
                break;
            }
        }
        else if (as_w == DAP_DATA_BP_ADDR_DSPACE)
        {
            if (Dbg_WriteVirtualMemoryDSpace_PIL(addr, word, pil_w) < 0)
            {
                break;
            }
        }
        else
        {
            Dbg_WriteVirtualMemoryISpace_PIL(addr, word, pil_w);
        }
        addr++;
        words_written++;
    }

    free(buf);
    server->current_command.context.write_memory.bytes_written = words_written * 2;
    return 0;
}

/// @brief DAP command to retrieve source file content
/// @param server DAP server instance
/// @return 0 on success, -1 on error
static int cmd_source(DAPServer *server)
{
    if (!server)
    {
        return -1;
    }

    // NOTE: context.source is not available in current libdap API
    // This command needs to be reimplemented when libdap adds source context support
    dap_server_send_output_category(
        server, DAP_OUTPUT_STDERR,
        "Error: Source command not yet implemented in current DAP library version\n");
    return -1;

    /* TODO: Reimplement when libdap adds source context
    int sourceReference = server->current_command.context.source.source_reference;

    // Load source file content
    char *content = load_source_file_by_reference(sourceReference);

    if (!content) {
        dap_server_send_output_category(server, DAP_OUTPUT_STDERR,
                                        "Error: Could not load source file\n");
        return -1;
    }

    // Store in context for response
    server->current_command.context.source.content = content;

    return 0;
    */
}

// cpu/cpu_disasm.c
void disasm_op_to_str(char *return_string, uint16_t max_len, uint16_t operand);

/// @brief DAP command to disassemble
/// @param server
/// @return
// Read one word for the disassembler from the requested address space
// (trap-free Dbg_* reads). Returns the word, or a negative value if it
// cannot be read.
static int read_disasm_word(DAPDataBreakpointAddressSpace addr_space, int virtual_address,
                            int8_t pil)
{
    int word;
    switch (addr_space)
    {
    case DAP_DATA_BP_ADDR_PHYSICAL:
        word = Dbg_ReadPhysicalMemory((uint32_t)virtual_address);
        break;
    case DAP_DATA_BP_ADDR_DSPACE:
        word = Dbg_ReadVirtualMemoryDSpace_PIL(virtual_address, pil);
        break;
    case DAP_DATA_BP_ADDR_ISPACE:
    default:
        // Default: I-space (instructions are always in I-space)
        word = Dbg_ReadVirtualMemoryISpace_PIL(virtual_address, pil);
        break;
    }
    return word;
}

// Disassembly text for one word: "<octal> <mnemonic>", or a marker when the
// word could not be read (word < 0).
static void format_disasm_text(char *text, size_t text_size, int word)
{
    if (word < 0)
    {
        // The word could not be read (page not present, or address
        // outside installed memory). Say so - substituting a zero here
        // would disassemble as a perfectly plausible "000000 STZ 0".
        snprintf(text, text_size, "?????? <unreadable>");
    }
    else
    {
        // Disassemble the instruction
        uint16_t operand = (uint16_t)word;
        char operand_str[50];
        disasm_op_to_str(operand_str, sizeof(operand_str), operand);
        snprintf(text, text_size, "%06o %s", operand, operand_str);
    }
}

static int cmd_disassemble(DAPServer *server)
{
    uint16_t memory_reference = server->current_command.context.disassemble.memory_reference;
    int offset = server->current_command.context.disassemble.offset; // Offset in bytes
    int instruction_offset =
        server->current_command.context.disassemble
            .instruction_offset; // Offset in instructions (relative to the memory reference)
    int instruction_count = server->current_command.context.disassemble
                                .instruction_count; // Number of instructions to disassemble
    bool resolve_symbols =
        server->current_command.context.disassemble.resolve_symbols; // Whether to resolve symbols
    DAPDataBreakpointAddressSpace addr_space =
        server->current_command.context.disassemble.address_space;
    int8_t pil = server->current_command.context.disassemble.pil;

    int virtual_address = memory_reference + offset + instruction_offset;

    // Allocate memory for the instructions; zeroed, so an entry that is skipped carries no source and no stray pointer
    server->current_command.context.disassemble.instructions =
        (DisassembleInstruction *)calloc((size_t)instruction_count, sizeof(DisassembleInstruction));
    if (!server->current_command.context.disassemble.instructions)
    {
        return -1;
    }

    // Clear the instructions
    memset(server->current_command.context.disassemble.instructions, 0,
           instruction_count * sizeof(DisassembleInstruction));

    // Set the actual instruction count to 0
    server->current_command.context.disassemble.actual_instruction_count = 0;

    // Loop through the instructions and disassemble each one
    for (int i = 0; i < instruction_count; i++)
    {
        // Get pointer to the instruction
        DisassembleInstruction *instruction =
            &server->current_command.context.disassemble.instructions
                 [server->current_command.context.disassemble.actual_instruction_count];
        if (virtual_address < 0)
        {
            // Might happen if the instruction offset is too large
            continue;
        }
        else
        {

            // Read instruction word using the requested address space + PIL
            int word = read_disasm_word(addr_space, virtual_address, pil);
            // Get the address of the instruction (DAP SPEC says it must be hex)
            char address_str[10];
            snprintf(address_str, sizeof(address_str), "0x%04x", virtual_address);
            instruction->address = strdup(address_str);

            char instruction_str[100];
            format_disasm_text(instruction_str, sizeof(instruction_str), word);

            instruction->instruction = strdup(instruction_str);
            instruction->symbol = NULL;
            if (resolve_symbols)
            {
                const char *sym = debugger_get_symbol_for_address(virtual_address);
                if (sym)
                {
                    instruction->symbol = strdup(sym);
                }
            }

            // The source line of the instruction from the line map (the same lookup the stack frames use), so the
            // Disassembly view can show the source line above its instructions.
            instruction->source_path = NULL;
            instruction->line = 0;
            if (s_symbol_tables.symbol_table_map)
            {
                int sline = symbols_get_line(s_symbol_tables.symbol_table_map, (uint16_t)virtual_address);
                const char *sfile = symbols_get_file(s_symbol_tables.symbol_table_map, (uint16_t)virtual_address);
                if (sline > 0 && sfile)
                {
                    instruction->source_path = resolve_source_path(server, sfile);
                    instruction->line = sline;
                }
            }
        }

        // Add the instruction to the instructions array
        server->current_command.context.disassemble.actual_instruction_count++;
        virtual_address++;
    }
    return 0;
}

// Console output callback - buffers characters for later sending from debugger thread.
// This runs in the CPU thread so must NOT call dap_server_send_event directly.
static void debugger_console_output(Device *dev, char c)
{
    for (int i = 0; i < console_capture_count; i++)
    {
        if (console_captures[i].device == dev)
        {
            // Buffer the character in the ring buffer (lock-free single producer)
            int next = (console_captures[i].ring_head + 1) % CONSOLE_RING_SIZE;
            if (next != console_captures[i].ring_tail)
            {
                console_captures[i].ring[(int)console_captures[i].ring_head] = (unsigned char)c;
                console_captures[i].ring_head = next;
            }
            // else: ring full, drop character

            // Also call original callback so terminal still works normally
            if (console_captures[i].original_output)
            {
                console_captures[i].original_output(dev, c);
            }
            return;
        }
    }
}

// Flush buffered console output as DAP events. Called from debugger thread
// via cmd_check_cpu_events. Batches all buffered characters per terminal
// into a single event to avoid flooding the DAP connection.
static void flush_console_output(void)
{
    for (int i = 0; i < console_capture_count; i++)
    {
        ConsoleCapture *cap = &console_captures[i];

        if (cap->ring_tail == cap->ring_head)
        {
            continue; // Nothing buffered for this terminal
        }

        // Collect all buffered characters into text and hex strings
        char text_buf[4096];
        char hex_buf[8192];
        int text_len = 0;
        int hex_len = 0;

        while (cap->ring_tail != cap->ring_head)
        {
            unsigned char c = cap->ring[(int)cap->ring_tail];
            cap->ring_tail = (cap->ring_tail + 1) % CONSOLE_RING_SIZE;

            // Append to hex buffer
            if (hex_len + 2 < (int)sizeof(hex_buf))
            {
                hex_len += snprintf(hex_buf + hex_len, sizeof(hex_buf) - hex_len, "%02X", c);
            }

            // Append to text buffer (printable or whitespace as-is, others as '.')
            if (text_len + 1 < (int)sizeof(text_buf))
            {
                if ((c >= 32 && c < 127) || c == '\r' || c == '\n' || c == '\t')
                {
                    text_buf[text_len++] = (char)c;
                }
                else
                {
                    text_buf[text_len++] = '.';
                }
            }
        }

        text_buf[text_len] = '\0';
        hex_buf[hex_len] = '\0';

        // Build the data JSON string with terminal address and full hex payload
        char data_str[8256];
        snprintf(data_str, sizeof(data_str), "{\"terminal\":%d,\"hex\":\"%s\"}",
                 cap->terminal_address, hex_buf);

        // Send one batched event per terminal
        cJSON *body = cJSON_CreateObject();
        cJSON_AddStringToObject(body, "category", "stdout");
        cJSON_AddStringToObject(body, "output", text_buf);
        cJSON_AddStringToObject(body, "data", data_str);
        dap_server_send_event(cap->server, "output", body);
        // body ownership transferred to dap_server_send_event, do NOT delete
    }
}

// DAP command callback: enable/disable console capture on a terminal
static int cmd_console_enable(DAPServer *server)
{
    if (!server)
    {
        return -1;
    }

    ConsoleEnableContext *ctx = &server->current_command.context.console_enable;
    int addr = ctx->terminal;
    bool enable = ctx->enable;

    if (enable)
    {
        // Check if already capturing this terminal
        for (int i = 0; i < console_capture_count; i++)
        {
            if (console_captures[i].terminal_address == addr)
            {
                return 0; // Already enabled
            }
        }

        if (console_capture_count >= MAX_CONSOLE_CAPTURES)
        {
            return -1;
        }

        Device *dev = devmgr_get_device_by_address(addr);
        if (!dev)
        {
            return -1;
        }

        // Save original callback and install our hook
        ConsoleCapture *cap = &console_captures[console_capture_count++];
        cap->device = dev;
        cap->terminal_address = addr;
        cap->original_output = dev->charCallbacks.outputFunc;
        cap->server = server;
        cap->ring_head = 0;
        cap->ring_tail = 0;

        dev_set_character_output(dev, debugger_console_output);
    }
    else
    {
        // Disable: restore original callback
        for (int i = 0; i < console_capture_count; i++)
        {
            if (console_captures[i].terminal_address == addr)
            {
                dev_set_character_output(console_captures[i].device,
                                         console_captures[i].original_output);
                // Remove from array by shifting
                for (int j = i; j < console_capture_count - 1; j++)
                {
                    console_captures[j] = console_captures[j + 1];
                }
                console_capture_count--;
                break;
            }
        }
    }

    return 0;
}

// DAP command callback: write input to a terminal
static int cmd_console_write(DAPServer *server)
{
    if (dump_refuses(server))
    {
        return -1;
    }
    if (!server)
    {
        return -1;
    }

    ConsoleWriteContext *ctx = &server->current_command.context.console_write;
    int addr = ctx->terminal;

    Device *dev = devmgr_get_device_by_address(addr);
    if (!dev)
    {
        return -1;
    }

    if (ctx->hex && ctx->input)
    {
        // Hex mode: parse pairs of hex digits
        const char *p = ctx->input;
        while (*p)
        {
            if (*(p + 1))
            {
                char hex[3] = {p[0], p[1], '\0'};
                unsigned int byte_val;
                if (sscanf(hex, "%02x", &byte_val) == 1)
                {
                    terminal_queue_key_code(dev, (uint8_t)byte_val);
                }
                p += 2;
            }
            else
            {
                break;
            }
        }
    }
    else if (ctx->input)
    {
        // Text mode: send each character
        const char *p = ctx->input;
        while (*p)
        {
            terminal_queue_key_code(dev, (uint8_t)*p);
            p++;
        }
    }

    return 0;
}

/**
 * @brief Map libsymbols type to DAP symbol type string
 */
static const char *symbol_type_to_dap_string(symbol_type_t type)
{
    switch (type)
    {
    case SYMBOL_TYPE_FUNCTION:
        return "function";
    case SYMBOL_TYPE_VARIABLE:
        return "variable";
    default:
        return "label";
    }
}

/**
 * @brief Symbol list callback - returns all symbols from all symbol tables
 */
/* Number of symbols cmd_symbol_list() will emit: every debug-info function
 * and its variables, plus every entry of the three flat tables (an upper
 * bound: file and line entries are skipped later). */
static size_t count_symbols(symbol_table_t *const flat_tables[3])
{
    /* Count total symbols across all tables */
    size_t total = 0;

    if (s_symbol_tables.debug_info)
    {
        for (int f = 0; f < s_symbol_tables.debug_info->function_count; f++)
        {
            total++; /* the function itself */
            total += (size_t)s_symbol_tables.debug_info->functions[f].variable_count;
        }
    }

    for (int t = 0; t < 3; t++)
    {
        if (flat_tables[t])
        {
            total += flat_tables[t]->count;
        }
    }
    return total;
}

/* Append the C debug-info functions and their variables to syms starting
 * at index n; returns the new count. */
static int add_debug_info_symbols(DAPSymbol *syms, int n)
{
    if (s_symbol_tables.debug_info)
    {
        for (int f = 0; f < s_symbol_tables.debug_info->function_count; f++)
        {
            symbol_function_t *func = &s_symbol_tables.debug_info->functions[f];
            syms[n].name = func->name ? strdup(func->name) : strdup("(unknown)");
            syms[n].address = func->start_address;
            syms[n].type = strdup("function");
            syms[n].source_path = NULL;
            syms[n].line = 0;
            n++;

            for (int v = 0; v < func->variable_count; v++)
            {
                symbol_variable_t *var = &func->variables[v];
                syms[n].name = var->name ? strdup(var->name) : strdup("(unknown)");
                syms[n].address = func->start_address;
                syms[n].type = strdup("variable");
                syms[n].source_path = NULL;
                syms[n].line = 0;
                n++;
            }
        }
    }
    return n;
}

static int cmd_symbol_list(DAPServer *server)
{
    if (!server)
    {
        return -1;
    }

    symbol_table_t *flat_tables[] = {
        s_symbol_tables.symbol_table_stabs,
        s_symbol_tables.symbol_table_map,
        s_symbol_tables.symbol_table_aout,
    };
    size_t total = count_symbols(flat_tables);

    if (total == 0)
    {
        server->current_command.context.symbol_list.symbols = NULL;
        server->current_command.context.symbol_list.symbol_count = 0;
        return 0;
    }

    DAPSymbol *syms = calloc(total, sizeof(DAPSymbol));
    if (!syms)
    {
        return -1;
    }

    int n = 0;

    /* 1. C debug info: functions and their variables */
    n = add_debug_info_symbols(syms, n);

    /* 2. Flat symbol tables (stabs, map, aout) */
    for (int t = 0; t < 3; t++)
    {
        symbol_table_t *tbl = flat_tables[t];
        if (!tbl)
        {
            continue;
        }

        for (size_t i = 0; i < tbl->count; i++)
        {
            symbol_entry_t *e = &tbl->entries[i];

            /* Skip file and line entries - not useful as symbols */
            if (e->type == SYMBOL_TYPE_FILE || e->type == SYMBOL_TYPE_LINE)
            {
                continue;
            }

            syms[n].name = e->name ? strdup(e->name) : strdup("(unknown)");
            syms[n].address = e->address;
            syms[n].type = strdup(symbol_type_to_dap_string(e->type));
            syms[n].source_path = e->filename ? strdup(e->filename) : NULL;
            syms[n].line = e->line;
            n++;
        }
    }

    server->current_command.context.symbol_list.symbols = syms;
    server->current_command.context.symbol_list.symbol_count = n;

    return 0;
}

/* ------------------------------------------------------------------ */
/* CPU trace ring (custom DAP commands setCpuTracing / getCpuTraceRing,  */
/* shared with RetroCore). The ring itself is the one --ring-dump uses   */
/* (cpu.c); these only switch its recording and read it.               */
/* ------------------------------------------------------------------ */

/// @brief setCpuTracing: switch ring recording and the single-PC filter.
///
/// The ring has a fixed size (CPU_RING_CAPACITY), so a requested ringCapacity
/// other than 0 cannot resize it; the reply carries the real capacity. A
/// ringCapacity of 0 turns recording off, as the protocol defines. A request
/// without pcFilter clears the filter (dap_server.h, SetCpuTracingContext).
static int cmd_set_cpu_tracing(DAPServer *server)
{
    if (!server)
    {
        return -1;
    }
    SetCpuTracingContext *ctx = &server->current_command.context.set_cpu_tracing;

    bool enabled = cpu_ring_tracing_enabled();
    if (ctx->has_enabled)
    {
        enabled = ctx->enabled;
    }
    if (ctx->has_ring_capacity && ctx->ring_capacity == 0)
    {
        enabled = false;
    }
    cpu_ring_set_tracing(enabled, ctx->has_pc_filter, (uint16_t)ctx->pc_filter);

    uint16_t filter = 0;
    ctx->resp_enabled = enabled;
    ctx->resp_ring_enabled = enabled;
    ctx->resp_ring_capacity = enabled ? CPU_RING_CAPACITY : 0;
    ctx->resp_has_pc_filter = cpu_ring_pc_filter(&filter);
    ctx->resp_pc_filter = filter;
    return 0;
}

/// @brief getCpuTraceRing: the most recent retired instructions, oldest first.
///
/// Each entry's text is the same row --ring-dump prints: level, PC, opcode,
/// disassembly, then A, STS, PID, PIE, IID, IIE and the device interrupt bits
/// as they were right after the instruction. Exact while the CPU is paused
/// (see cpu_ring_snapshot).
static int cmd_get_cpu_trace_ring(DAPServer *server)
{
    if (!server)
    {
        return -1;
    }
    GetCpuTraceRingContext *ctx = &server->current_command.context.get_cpu_trace_ring;

    int want = ctx->max_entries > 0 && ctx->max_entries < CPU_RING_CAPACITY ? ctx->max_entries
                                                                            : CPU_RING_CAPACITY;
    CpuRingEntry *raw = malloc((size_t)want * sizeof(CpuRingEntry));
    if (!raw)
    {
        return -1;
    }
    int n = cpu_ring_snapshot(raw, want);

    ctx->header = strdup("PIL     PC  OPCODE  DISASM                        A   STS   PID   PIE   "
                         "IID   IIE DEVBITS");
    ctx->ring_capacity = CPU_RING_CAPACITY;
    ctx->total_instructions_executed = g_instr_counter;
    ctx->entries = n > 0 ? calloc((size_t)n, sizeof(DAPTraceEntry)) : NULL;
    if (n > 0 && !ctx->entries)
    {
        free(raw);
        return -1;
    }

    for (int i = 0; i < n; i++)
    {
        const CpuRingEntry *e = &raw[i];
        char disasm[128];
        char text[256];
        disasm_op_to_str(disasm, sizeof(disasm), e->opcode);
        snprintf(text, sizeof(text), "%2d %06o %06o %-24s %06o %04x %04x %04x %04x %04x %04x",
                 e->pil, e->pc, e->opcode, disasm, e->a_reg, e->sts, e->pid, e->pie, e->iid,
                 e->iie, e->devbits);

        /* The mnemonic is the first word of the disassembly. */
        size_t len = strcspn(disasm, " \t");
        char *name = malloc(len + 1);
        if (name)
        {
            memcpy(name, disasm, len);
            name[len] = '\0';
        }

        ctx->entries[i].pc = e->pc;
        ctx->entries[i].opcode = e->opcode;
        ctx->entries[i].op_code_name = name;
        ctx->entries[i].text = strdup(text);
    }
    ctx->entry_count = n;

    free(raw);
    return 0;
}

#ifndef __EMSCRIPTEN__
/* The callbacks as libdap gets them: on the attached program's CPU, which stays while one runs. A
 * request that needs a program is refused when there is none (BOUND); the others are made (FREE). */
#define BOUND_CALLBACK(name)                                                                       \
    static int name##_bound(DAPServer *server)                                                     \
    {                                                                                              \
        Nd100Cpu *const before = use_begin();                                                      \
        const int r = cpu_bound() ? name(server) : -1;                                             \
        use_end(before);                                                                           \
        return r;                                                                                  \
    }
#define FREE_CALLBACK(name)                                                                        \
    static int name##_bound(DAPServer *server)                                                     \
    {                                                                                              \
        Nd100Cpu *const before = use_begin();                                                      \
        const int r = name(server);                                                                \
        use_end(before);                                                                           \
        return r;                                                                                  \
    }
// clang-format off
BOUND_CALLBACK(cmd_launch_callback)
FREE_CALLBACK(cmd_attach_callback)
FREE_CALLBACK(cmd_configuration_done)
BOUND_CALLBACK(cmd_restart)
FREE_CALLBACK(cmd_disconnect)
FREE_CALLBACK(cmd_terminate)
FREE_CALLBACK(cmd_wait_for_debugger)
FREE_CALLBACK(cmd_release_debugger)
FREE_CALLBACK(cmd_check_cpu_events)
BOUND_CALLBACK(cmd_next)
BOUND_CALLBACK(cmd_step_in)
BOUND_CALLBACK(cmd_step_out)
BOUND_CALLBACK(cmd_pause)
BOUND_CALLBACK(cmd_continue)
FREE_CALLBACK(on_set_exception_breakpoints)
BOUND_CALLBACK(cmd_set_breakpoints)
BOUND_CALLBACK(cmd_set_instruction_breakpoints)
BOUND_CALLBACK(cmd_data_breakpoint_info)
BOUND_CALLBACK(cmd_set_data_breakpoints)
BOUND_CALLBACK(cmd_stack_trace)
BOUND_CALLBACK(cmd_scopes)
BOUND_CALLBACK(cmd_variables)
BOUND_CALLBACK(cmd_set_variable)
BOUND_CALLBACK(cmd_evaluate)
BOUND_CALLBACK(cmd_set_function_breakpoints)
BOUND_CALLBACK(cmd_read_memory)
BOUND_CALLBACK(cmd_write_memory)
BOUND_CALLBACK(cmd_disassemble)
FREE_CALLBACK(cmd_source)
BOUND_CALLBACK(cmd_console_enable)
BOUND_CALLBACK(cmd_console_write)
BOUND_CALLBACK(cmd_symbol_list)
BOUND_CALLBACK(cmd_set_cpu_tracing)
BOUND_CALLBACK(cmd_get_cpu_trace_ring)
FREE_CALLBACK(cmd_set_radix)
// clang-format on

int debugger_bind_server(DAPServer *server)
{
    if (!server)
    {
        return -1;
    }
    g_dap_server = server;

    // The machine does not stop for the debugger at its interrupts and faults, so none is offered
    server->hide_exception_filters = true;

    // Hook up callbacks

    // Register launch callback
    dap_server_register_command_callback(server, DAP_CMD_LAUNCH, cmd_launch_callback_bound);
    dap_server_register_command_callback(server, DAP_CMD_ATTACH, cmd_attach_callback_bound);

    // Register configuration done callback
    dap_server_register_command_callback(server, DAP_CMD_CONFIGURATION_DONE, cmd_configuration_done_bound);

    // Register restart callback
    dap_server_register_command_callback(server, DAP_CMD_RESTART, cmd_restart_bound);

    // Disconnect request
    dap_server_register_command_callback(server, DAP_CMD_DISCONNECT, cmd_disconnect_bound);

    // Terminate request
    dap_server_register_command_callback(server, DAP_CMD_TERMINATE, cmd_terminate_bound);

    // Hook up commands for stopping and starting the debugger's access to the CPU
    dap_server_register_command_callback(server, DAP_WAIT_FOR_DEBUGGER, cmd_wait_for_debugger_bound);
    dap_server_register_command_callback(server, DAP_RELEASE_DEBUGGER, cmd_release_debugger_bound);
    dap_server_register_command_callback(server, DAP_CHECK_CPU_EVENTS, cmd_check_cpu_events_bound);

    // Set up stepping callbacks through command callbacks only
    // Register command-specific implementations using the wrapper functions
    dap_server_register_command_callback(server, DAP_CMD_NEXT, cmd_next_bound);
    dap_server_register_command_callback(server, DAP_CMD_STEP_IN, cmd_step_in_bound);
    dap_server_register_command_callback(server, DAP_CMD_STEP_OUT, cmd_step_out_bound);

    // Register pause callback
    dap_server_register_command_callback(server, DAP_CMD_PAUSE, cmd_pause_bound);

    // Register continue callback
    dap_server_register_command_callback(server, DAP_CMD_CONTINUE, cmd_continue_bound);

    // Register exception breakpoint callback
    dap_server_register_command_callback(server, DAP_CMD_SET_EXCEPTION_BREAKPOINTS, on_set_exception_breakpoints_bound);

    // Register breakpoint callbacks
    dap_server_register_command_callback(server, DAP_CMD_SET_BREAKPOINTS, cmd_set_breakpoints_bound);
    dap_server_register_command_callback(server, DAP_CMD_SET_INSTRUCTION_BREAKPOINTS, cmd_set_instruction_breakpoints_bound);
    dap_server_register_command_callback(server, DAP_CMD_DATA_BREAKPOINT_INFO, cmd_data_breakpoint_info_bound);
    dap_server_register_command_callback(server, DAP_CMD_SET_DATA_BREAKPOINTS, cmd_set_data_breakpoints_bound);

    // Register stack trace callback
    dap_server_register_command_callback(server, DAP_CMD_STACK_TRACE, cmd_stack_trace_bound);

    // Register scopes callback
    dap_server_register_command_callback(server, DAP_CMD_SCOPES, cmd_scopes_bound);

    // Register variables callback
    dap_server_register_command_callback(server, DAP_CMD_VARIABLES, cmd_variables_bound);

    // Register set variable callback
    dap_server_register_command_callback(server, DAP_CMD_SET_VARIABLE, cmd_set_variable_bound);

    // Expression evaluation
    dap_server_register_command_callback(server, DAP_CMD_EVALUATE, cmd_evaluate_bound);

    // Function breakpoints
    dap_server_register_command_callback(server, DAP_CMD_SET_FUNCTION_BREAKPOINTS, cmd_set_function_breakpoints_bound);

    // Register read memory callback
    dap_server_register_command_callback(server, DAP_CMD_READ_MEMORY, cmd_read_memory_bound);

    // Register write memory callback
    dap_server_register_command_callback(server, DAP_CMD_WRITE_MEMORY, cmd_write_memory_bound);

    // Register disassemble callback
    dap_server_register_command_callback(server, DAP_CMD_DISASSEMBLE, cmd_disassemble_bound);

    // Register source callback
    dap_server_register_command_callback(server, DAP_CMD_SOURCE, cmd_source_bound);

    // Console I/O
    dap_server_register_command_callback(server, DAP_CMD_CONSOLE_ENABLE, cmd_console_enable_bound);
    dap_server_register_command_callback(server, DAP_CMD_CONSOLE_WRITE, cmd_console_write_bound);

    // Symbol listing
    dap_server_register_command_callback(server, DAP_CMD_SYMBOL_LIST, cmd_symbol_list_bound);

    // CPU trace ring (custom, shared with RetroCore)
    dap_server_register_command_callback(server, DAP_CMD_SET_CPU_TRACING, cmd_set_cpu_tracing_bound);
    dap_server_register_command_callback(server, DAP_CMD_GET_CPU_TRACE_RING, cmd_get_cpu_trace_ring_bound);
    // The radix whole numbers are shown in (custom, ND emulators)
    dap_server_register_command_callback(server, DAP_CMD_SET_RADIX, cmd_set_radix_bound);
    server->format_number = radix_frame_number;

    // Configure which capabilities are supported
    set_default_dap_capabilities(server);
    bkpt_set_log_hook(dbg_log_hook); // logpoints: their text to the client (dbg_log_hook)

    return 0;
}

#endif /* __EMSCRIPTEN__ */

/// @brief Initialize the DAP server
/// @param port The port to listen on
/// @return 0 if successful, -1 if error
/// @details This function initializes the DAP server.
/// It creates a new DAP server instance and registers the necessary callbacks.
/// It then starts the server and returns the result.
int debugger_ndx_server_init(int port)
{
    // Initialize DAP server
    DAPServerConfig config = {
        .transport = {.type = DAP_TRANSPORT_TCP,
                      .config = {.tcp = {.host = "localhost", .port = port}}},
    };

    g_dap_server = dap_server_create(&config);
    if (!g_dap_server)
    {
        return -1;
    }

    (void)debugger_bind_server(g_dap_server);

    // Start server and transport layer
    int result = dap_server_start(g_dap_server);
    if (result != 0)
    {
        return result;
    }

    return 0;
}

int debugger_ndx_server_stop(void)
{
    if (!g_dap_server)
    {
        return -1;
    }

    dap_server_stop(g_dap_server);
    dap_server_free(g_dap_server);
    g_dap_server = NULL;
    return 0;
}

void debugger_kbd_input(char c)
{

    if (c == 'q')
    {
        cpu_set_run_mode(CPU_SHUTDOWN);
    }

    // Print the current PC and run mode
    if (c == '.')
    {
        int run_mode = cpu_get_run_mode();

        LOG(LOG_CAT_DAP, LOG_INFO, "P=%6o  RunMode=%d", gPC, run_mode);
    }

    // Step the CPU
    if (c == ' ')
    {
        cpu_run(1);
        LOG(LOG_CAT_DAP, LOG_INFO, "%6o", gPC);
    }

    // Disassemble the instruction at the current PC
    if (c == 'd')
    {
        int run_mode = cpu_get_run_mode();
        LOG(LOG_CAT_DAP, LOG_INFO, "P=%6o  RunMode=%d", gPC, run_mode);

        int virtual_address = gPC;
        for (int i = 0; i < 10; i++)
        {

            uint16_t operand = Dbg_ReadVirtualMemoryISpace(virtual_address);

            // Disassemble the instruction
            char operand_str[50];
            disasm_op_to_str(operand_str, sizeof(operand_str), operand);

            const char *sym = debugger_get_symbol_for_address(virtual_address);

            /* One line per address: the address, the word, the mnemonic and,
             * when the address has one, the symbol it belongs to. */
            LOG(LOG_CAT_DAP, LOG_INFO, "[%06o] %06o %s%s%s%s", virtual_address, operand,
                operand_str, sym ? "    (" : "", sym ? sym : "", sym ? ")" : "");

            virtual_address++;
        }
    }
}

/* ================================================================
   WASM: In-process DAP server init and public API functions
   ================================================================ */
#ifdef __EMSCRIPTEN__

/// @brief Initialize DAP server struct in-process for WASM (no transport, no thread)
static int ndx_server_init_wasm(void)
{
    /* Allocate server struct directly (no dap_server_create which needs transport) */
    g_dap_server = (DAPServer *)calloc(1, sizeof(DAPServer));
    if (!g_dap_server)
    {
        LOG(LOG_CAT_DAP, LOG_ERROR, "Failed to allocate DAP server struct for WASM\n");
        return -1;
    }

    g_dap_server->is_initialized = true;
    g_dap_server->is_running = true;
    g_dap_server->attached = true;
    g_dap_server->debugger_state.has_stopped = false;
    g_dap_server->debugger_state.current_thread_id = 1;

    /* Register all the same callbacks as native */
    dap_server_register_command_callback(g_dap_server, DAP_CMD_NEXT, cmd_next);
    dap_server_register_command_callback(g_dap_server, DAP_CMD_STEP_IN, cmd_step_in);
    dap_server_register_command_callback(g_dap_server, DAP_CMD_STEP_OUT, cmd_step_out);
    dap_server_register_command_callback(g_dap_server, DAP_CMD_CONTINUE, cmd_continue);
    dap_server_register_command_callback(g_dap_server, DAP_CMD_STACK_TRACE, cmd_stack_trace);
    dap_server_register_command_callback(g_dap_server, DAP_CMD_SCOPES, cmd_scopes);
    dap_server_register_command_callback(g_dap_server, DAP_CMD_VARIABLES, cmd_variables);
    dap_server_register_command_callback(g_dap_server, DAP_CMD_DISASSEMBLE, cmd_disassemble);
    dap_server_register_command_callback(g_dap_server, DAP_CMD_READ_MEMORY, cmd_read_memory);
    dap_server_register_command_callback(g_dap_server, DAP_CMD_CONSOLE_ENABLE, cmd_console_enable);
    dap_server_register_command_callback(g_dap_server, DAP_CMD_CONSOLE_WRITE, cmd_console_write);
    dap_server_register_command_callback(g_dap_server, DAP_CMD_SYMBOL_LIST, cmd_symbol_list);

    LOG(LOG_CAT_DAP, LOG_INFO, "WASM DAP debugger initialized (in-process, no transport)\n");
    return 0;
}

/// @brief Get the DAP server pointer for direct struct access
/* Currently unused: nothing in this tree calls it. Kept deliberately. */
DAPServer *debugger_dbg_get_server(void)
{
    return g_dap_server;
}

/* --- Helper: Free a variable array filled by add_variable_to_array --- */
static void dbg_free_variable_array(void)
{
    if (!g_dap_server)
    {
        return;
    }
    DAPVariable *arr = g_dap_server->current_command.context.variables.variable_array;
    int count = g_dap_server->current_command.context.variables.variable_count;
    if (arr)
    {
        for (int i = 0; i < count; i++)
        {
            if (arr[i].name)
            {
                free(arr[i].name);
            }
            if (arr[i].value)
            {
                free(arr[i].value);
            }
            if (arr[i].type)
            {
                free(arr[i].type);
            }
            if (arr[i].evaluate_name)
            {
                free(arr[i].evaluate_name);
            }
        }
        free(arr);
        g_dap_server->current_command.context.variables.variable_array = NULL;
    }
    g_dap_server->current_command.context.variables.variable_count = 0;
}

/* JSON buffer for returning data to JS */
static char dbg_json_buf[32768];

/// @brief Get scopes as JSON string
/// @return JSON array of scope objects
const char *debugger_dbg_get_scopes_json(void)
{
    if (!g_dap_server)
    {
        return "[]";
    }

    /* Call the scopes callback directly */
    g_dap_server->current_command.context.scopes.frame_id = 0;
    cmd_scopes(g_dap_server);

    /* Build JSON from the scopes array */
    int pos = 0;
    pos += snprintf(dbg_json_buf + pos, sizeof(dbg_json_buf) - pos, "[");

    DAPScope *scopes = g_dap_server->current_command.context.scopes.scopes;
    int count = g_dap_server->current_command.context.scopes.scope_count;

    for (int i = 0; i < count && pos < (int)sizeof(dbg_json_buf) - 256; i++)
    {
        if (i > 0)
        {
            pos += snprintf(dbg_json_buf + pos, sizeof(dbg_json_buf) - pos, ",");
        }
        pos += snprintf(dbg_json_buf + pos, sizeof(dbg_json_buf) - pos,
                        "{\"name\":\"%s\",\"variablesReference\":%d,\"expensive\":%s}",
                        scopes[i].name ? scopes[i].name : "", scopes[i].variables_reference,
                        scopes[i].expensive ? "true" : "false");
    }
    pos += snprintf(dbg_json_buf + pos, sizeof(dbg_json_buf) - pos, "]");

    /* Free scope names */
    if (scopes)
    {
        for (int i = 0; i < count; i++)
        {
            if (scopes[i].name)
            {
                free(scopes[i].name);
            }
            if (scopes[i].source_path)
            {
                free(scopes[i].source_path);
            }
        }
        free(scopes);
        g_dap_server->current_command.context.scopes.scopes = NULL;
    }

    return dbg_json_buf;
}

/// @brief Get variables for a scope as JSON string
/// @param scope_id The scope/variables reference ID
/// @return JSON array of variable objects
const char *debugger_dbg_get_variables_json(int scope_id)
{
    if (!g_dap_server)
    {
        return "[]";
    }

    /* Set up context and call variables callback */
    g_dap_server->current_command.context.variables.variables_reference = scope_id;
    g_dap_server->current_command.context.variables.variable_count = 0;
    g_dap_server->current_command.context.variables.variable_array = NULL;
    cmd_variables(g_dap_server);

    /* Build JSON from the variable array */
    int pos = 0;
    pos += snprintf(dbg_json_buf + pos, sizeof(dbg_json_buf) - pos, "[");

    DAPVariable *vars = g_dap_server->current_command.context.variables.variable_array;
    int count = g_dap_server->current_command.context.variables.variable_count;

    for (int i = 0; i < count && pos < (int)sizeof(dbg_json_buf) - 512; i++)
    {
        if (i > 0)
        {
            pos += snprintf(dbg_json_buf + pos, sizeof(dbg_json_buf) - pos, ",");
        }
        pos += snprintf(dbg_json_buf + pos, sizeof(dbg_json_buf) - pos,
                        "{\"name\":\"%s\",\"value\":\"%s\",\"type\":\"%s\",\"variablesReference\":%"
                        "d,\"memoryReference\":%d}",
                        vars[i].name ? vars[i].name : "", vars[i].value ? vars[i].value : "",
                        vars[i].type ? vars[i].type : "", vars[i].variables_reference,
                        vars[i].memory_reference);
    }
    pos += snprintf(dbg_json_buf + pos, sizeof(dbg_json_buf) - pos, "]");

    /* Free the variable array */
    dbg_free_variable_array();

    return dbg_json_buf;
}

/// @brief Get stack trace as JSON string
/// @return JSON array of stack frame objects
const char *debugger_dbg_get_stack_trace_json(void)
{
    if (!g_dap_server)
    {
        return "[]";
    }

    /* Set up context and call stack trace callback */
    g_dap_server->current_command.context.stack_trace.start_frame = 0;
    g_dap_server->current_command.context.stack_trace.levels = MAX_STACK_FRAMES;
    g_dap_server->current_command.context.stack_trace.frames = NULL;
    g_dap_server->current_command.context.stack_trace.frame_count = 0;
    cmd_stack_trace(g_dap_server);

    /* Build JSON */
    int pos = 0;
    pos += snprintf(dbg_json_buf + pos, sizeof(dbg_json_buf) - pos, "[");

    DAPStackFrame *frames = g_dap_server->current_command.context.stack_trace.frames;
    int count = g_dap_server->current_command.context.stack_trace.frame_count;

    for (int i = 0; i < count && pos < (int)sizeof(dbg_json_buf) - 512; i++)
    {
        if (i > 0)
        {
            pos += snprintf(dbg_json_buf + pos, sizeof(dbg_json_buf) - pos, ",");
        }
        pos += snprintf(dbg_json_buf + pos, sizeof(dbg_json_buf) - pos,
                        "{\"id\":%d,\"name\":\"%s\",\"instructionPointerReference\":%d,\"line\":%d,"
                        "\"source\":\"%s\"}",
                        frames[i].id, frames[i].name ? frames[i].name : "",
                        frames[i].instruction_pointer_reference, frames[i].line,
                        frames[i].source_name ? frames[i].source_name : "");
    }
    pos += snprintf(dbg_json_buf + pos, sizeof(dbg_json_buf) - pos, "]");

    /* Free frames */
    if (frames)
    {
        for (int i = 0; i < count; i++)
        {
            if (frames[i].name)
            {
                free(frames[i].name);
            }
            if (frames[i].source_path)
            {
                free(frames[i].source_path);
            }
            if (frames[i].source_name)
            {
                free(frames[i].source_name);
            }
            if (frames[i].module_id)
            {
                free(frames[i].module_id);
            }
        }
        free(frames);
        g_dap_server->current_command.context.stack_trace.frames = NULL;
    }

    return dbg_json_buf;
}

/// @brief Get thread/runlevel info as JSON string
/// @return JSON array of thread objects (16 runlevels)
const char *debugger_dbg_get_threads_json(void)
{
    int pos = 0;
    pos += snprintf(dbg_json_buf + pos, sizeof(dbg_json_buf) - pos, "[");

    for (int lev = 0; lev < 16; lev++)
    {
        if (lev > 0)
        {
            pos += snprintf(dbg_json_buf + pos, sizeof(dbg_json_buf) - pos, ",");
        }

        uint16_t pcr = g_reg->reg_PCR[lev];
        int ring = pcr & 0x03;
        int pt, apt;
        if (pcr & (1 << 2))
        {
            pt = (pcr >> 11) & 0x0F;
            apt = (pcr >> 7) & 0x0F;
        }
        else
        {
            pt = (pcr >> 9) & 0x03;
            apt = (pcr >> 7) & 0x03;
        }
        uint16_t p_reg = g_reg->reg[lev][_P];
        bool is_current = (lev == gPIL);

        pos += snprintf(dbg_json_buf + pos, sizeof(dbg_json_buf) - pos,
                        "{\"id\":%d,\"name\":\"Level "
                        "%d\",\"pc\":%d,\"ring\":%d,\"pt\":%d,\"apt\":%d,\"current\":%s}",
                        lev, lev, p_reg, ring, pt, apt, is_current ? "true" : "false");
    }
    pos += snprintf(dbg_json_buf + pos, sizeof(dbg_json_buf) - pos, "]");

    return dbg_json_buf;
}

/// @brief Step in (single instruction into calls)
int debugger_dbg_step_in(void)
{
    if (!g_dap_server)
    {
        return -1;
    }
    g_dap_server->current_command.context.step.granularity = DAP_STEP_GRANULARITY_INSTRUCTION;
    return debugger_step_cpu(g_dap_server, STEP_IN);
}

/// @brief Step over (step past calls)
int debugger_dbg_step_over(void)
{
    if (!g_dap_server)
    {
        return -1;
    }
    g_dap_server->current_command.context.step.granularity = DAP_STEP_GRANULARITY_INSTRUCTION;
    return debugger_step_cpu(g_dap_server, STEP_OVER);
}

/// @brief Step out (run until return)
int debugger_dbg_step_out(void)
{
    if (!g_dap_server)
    {
        return -1;
    }
    return debugger_step_cpu(g_dap_server, STEP_OUT);
}

#endif /* __EMSCRIPTEN__ */

// Add this before the end of the #ifdef WITH_DEBUGGER section
#ifdef WITH_DEBUGGER
/**
 * @brief Find a symbol by address
 *
 * @param symtab Symbol table to search
 * @param address Memory address to look up
 * @return const char* Symbol name or NULL if not found
 */
const char *debugger_find_symbol_by_address(symbol_table_t *symtab, uint16_t address)
{
    if (!symtab)
    {
        return NULL;
    }

    const symbol_entry_t *entry = symbols_lookup_by_address(symtab, address);
    if (entry && entry->name)
    {
        return entry->name;
    }

    return NULL;
}

/**
 * @brief Helper function to find a symbol by address using the global symbol table
 *
 * @param address Memory address to look up
 * @return const char* Symbol name or NULL if not found
 */
const char *debugger_get_symbol_for_address(uint16_t address)
{
    return debugger_find_symbol_by_address(s_symbol_tables.symbol_table_aout, address);
}

/**
 * @brief Get source file and line for an address
 *
 * @param address Memory address to look up
 * @param line Pointer to store the line number
 * @return const char* Source filename or NULL if not found
 */
const char *debugger_get_source_location(uint16_t address, int *line)
{
    if (!s_symbol_tables.symbol_table_map || !line)
    {
        return NULL;
    }

    *line = symbols_get_line(s_symbol_tables.symbol_table_map, address);
    return symbols_get_file(s_symbol_tables.symbol_table_map, address);
}

/**
 * @brief Set up the default capabilities for the mock server
 *
 * This function configures which DAP capabilities our mock server
 * actually supports based on our implementation.
 *
 * @param server The DAP server instance
 * @return int The number of capabilities set
 */
static int set_default_dap_capabilities(DAPServer *server)
{
    if (!server)
    {
        return -1;
    }

    // a dump is looked at only: what it refuses is not offered
    bool run = true;
#ifndef __EMSCRIPTEN__
    int dumps = 0;
    int live = 0;
    pthread_mutex_lock(&s_programs_lock);
    for (int i = 0; i < DEBUGGER_PROGRAMS_MAX; i++)
    {
        dumps += s_programs[i].cpu && s_programs[i].stop_text;
        live += s_programs[i].cpu && !s_programs[i].stop_text;
    }
    pthread_mutex_unlock(&s_programs_lock);
    run = dumps == 0 || live > 0;
#endif

    return dap_server_set_capabilities(
        server,
        // Core session management
        DAP_CAP_CONFIG_DONE_REQUEST, true, DAP_CAP_RESTART_REQUEST, run, DAP_CAP_TERMINATE_REQUEST,
        true, DAP_CAP_TERMINATE_DEBUGGEE, true,
        // VS Code "View as hex" sends format {"hex": true} only when this is set (cmd_variables)
        DAP_CAP_VALUE_FORMATTING_OPTIONS, true,

        // Memory operations
        DAP_CAP_READ_MEMORY_REQUEST, true, DAP_CAP_WRITE_MEMORY_REQUEST, run,
        DAP_CAP_DISASSEMBLE_REQUEST, true,

        // Breakpoint features
        DAP_CAP_LOG_POINTS, run,              // Already works!
        DAP_CAP_STEPPING_GRANULARITY, run,    // Line/instruction stepping
        DAP_CAP_INSTRUCTION_BREAKPOINTS, run, // Assembly breakpoints
        DAP_CAP_DATA_BREAKPOINTS, run,        // Memory watchpoints

        // Expression evaluation and variable modification
        DAP_CAP_EVALUATE_FOR_HOVERS, true, DAP_CAP_SET_VARIABLE, run,
        DAP_CAP_CONDITIONAL_BREAKPOINTS, run, DAP_CAP_HIT_CONDITIONAL_BREAKPOINTS, run,
        DAP_CAP_FUNCTION_BREAKPOINTS, run,

        DAP_CAP_COUNT // End of list
    );
}
#endif // WITH_DEBUGGER

#endif // WITH_DEBUGGER

// Empty implementations when debugger is not enabled
#ifndef WITH_DEBUGGER

void debugger_start(void)
{
    // Do nothing when debugger is not enabled
}

int debugger_ndx_server_init(int port)
{
    (void)port;
    return -1; // Not implemented
}

int debugger_ndx_server_stop(void)
{
    return -1; // Not implemented
}

void debugger_kbd_input(char c)
{
    (void)c; // Unused parameter
}

#endif // !WITH_DEBUGGER

/* The functions the CPU calls in a WITH_DEBUGGER build (CpuDebuggerHooks, cpu_types.h). A
 * program that runs the machine with the debugger enabled calls this before machine_init
 * (nd100x, nd100wasm); without it machine_init fails by name. */
#ifdef WITH_DEBUGGER
static const CpuDebuggerHooks s_cpu_debugger_hooks = {
    debugger_start,
    debugger_stop_thread,
    debugger_build_stack_trace,
    debugger_update_jpl_entrypoint,
};

void debugger_install(void)
{
    cpu_set_debugger_hooks(&s_cpu_debugger_hooks);
}
#else
void debugger_install(void)
{
    /* the CPU is built without WITH_DEBUGGER and calls no debugger function */
}
#endif
