/*
 * nd100_run.h - load and run one ND-100 program (:PROG or :BPUN) to its end, as a library call.
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * Made for sintranx (its src/docs/emulator-run-program-request.md) and used by `nd100x --shell`
 * itself, so both load and run a program the same way (docs/RUN-PROGRAM-LIBRARY.md). The
 * loader is the shell's RUN-PROGRAM loader, moved here; the run loop is the machine loop the
 * shell handed the program to.
 *
 * Nothing here reads the host's standard input. The program's terminal bytes go through the
 * ConsoleIO of its session. Notices come back in the result for the caller to print; the one
 * exception is the loader's own listing, printed only when the request asks for it (verbose,
 * as the shell always did).
 *
 * A program runs on one CPU. A process has one, or, in a build with ND100X_CPU_LOCAL, as many as the
 * host makes with cpu_new() (cpu_types.h), one to a program, each on a thread of its own.
 */
#ifndef ND100_RUN_H
#define ND100_RUN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cpu_types.h"     /* CpuMonHandlerCtx */
#include "nd100x_ndmon.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Physical word address of Bank 2 of a 2-bank :PROG: the second 64K words, right above
 * Bank 1 (which the loader puts at physical = virtual). */
#define ND100_RUN_BANK2_PHYS_BASE 0x10000u

/* What the loader did. */
typedef enum Nd100LoadResult {
    ND100_LOAD_ARMED = 0,  /* loaded, P at its start, the CPU set running */
    ND100_LOAD_HELD,       /* a :BPUN with a non-zero action field: loaded, P set, CPU held */
    ND100_LOAD_FAILED      /* not loaded; why[] says why */
} Nd100LoadResult;

typedef struct Nd100Loaded {
    bool     is_prog;        /* :PROG (else :BPUN) */
    bool     two_bank;       /* :PROG with a Bank 2 */
    uint16_t first_bank2, last_bank2;
    uint16_t start;          /* P at the start */
    uint16_t action;         /* :BPUN action field */
    bool     no_start;       /* a :BPUN with an empty preamble: no start address in the file;
                              * first_bank2..last_bank2 then hold the range it loaded */
    char     notice[96];     /* a warning SINTRAN III prints with MON 64B while it loads, for the
                              * caller to print; "" when none. Today one: a :PROG whose header asks
                              * for a Bank 2 the file does not hold starts as a 1-bank program with
                              * PROG_BANK2_NOT_ON_FILE_TEXT (ndlib_types.h) */
} Nd100Loaded;

/* Can the program file be opened for reading? false with why[] set ("Cannot open ..."). */
bool nd100_run_can_open(const char *path, char *why, size_t whyn);

/* Load the program file at host path `path` as the shell's RUN-PROGRAM does: the CPU reset as a
 * fresh start leaves it (the run mode it had is kept), the image loaded, page tables 1 and 2
 * for a :PROG, P at the start, the program noted in ndmonlib. On the CPU the calling thread works with
 * (cpu_bind). verbose: the loader's own
 * listing on stdout (the shell); false prints nothing. */
Nd100LoadResult nd100_run_load(const char *path, bool verbose, Nd100Loaded *out, char *why,
                               size_t whyn);

/* A reentrant subsystem started from @ (ndmonlib's mon_command_program gave
 * MON_COMMAND_START_REENTRANT; mon_command_reentrant_found() names the segment and the start).
 * On the CPU the calling thread works with (cpu_bind), in the session the caller serves: the CPU
 * reset as for nd100_run_load, empty page tables 1 and 2 as for a two-bank :PROG, the program noted
 * in ndmonlib under `name`, the segment's pages entered (ndmonlib mon_nd100_reentrant_enter: segment
 * page n at program page LOGAD - 100B + n, RSEGM := the segment), the registers the program before
 * left (nd100x_ndmon_start_registers), P := start. Lane 2 (nd-lang
 * docs/measurements/reentrant-subsystem-start-2026-12-09.md section 5): a subsystem and a :PROG
 * file start with the same registers, and the start sets none of its own. out->start is `start`,
 * out->is_prog and out->two_bank are set. ND100_LOAD_ARMED, or ND100_LOAD_FAILED with why[]. */
Nd100LoadResult nd100_run_load_reentrant(const char *name, unsigned segment, uint16_t start,
                                         Nd100Loaded *out, char *why, size_t whyn);

/* An RT program from a loader segment (sintranx runs it; ndmonlib's mon_rt.h keeps the segment).
 * nd-lang docs/measurements/rt-start-lane2-2026-12-06.md: RT starts it at START ADDRESS with the
 * other registers from its register block (RTENT 011647B leaves them; all 0 the first time); the
 * words sit at the addresses the loader gave them; the normal and the alternative page table are
 * the same table (NPIT = APIT = 1B, as CHATSER, DEV1A and REGSA ran on lane 2). */
typedef struct Nd100RtImage {
    const uint16_t *words;  /* 64K words: the segment's words at their addresses */
    unsigned low, high;     /* the lowest and the highest address loaded */
    uint16_t regs[8];       /* P X T A D L S B: the register block RT starts it with */
    unsigned ring;          /* the segment's ring (NEW-SEGMENT n,2: 2) */
    /* A second segment (CHANGE-RT-DESCRIPTION's SEGMENT 2), NULL when none. nd-lang
     * docs/measurements/test-content-lane2-2026-12-17.md sections 4 and 8 (lane 2, DSDS of DS-LOAD-SW-D04):
     * segment one DSDSSEG has PIT 2 and protection RF, segment two DSDDSEG PIT 1 and RFW, and the description
     * NPIT 2B, APIT 1B; RT DSDS ran to its own end. */
    const uint16_t *words2; /* 64K words: segment two's words at their addresses */
    unsigned low2, high2;   /* its lowest and highest address loaded */
    unsigned npit, apit;    /* with words2: the page tables of segment one (normal) and segment two
                             * (alternative), 1 or 2 and not the same */
    bool fetch_only1;       /* segment one's protection is RF: its pages without the write permit */
} Nd100RtImage;

/* Load an RT image on the CPU the calling thread works with (cpu_bind): the CPU reset as for
 * nd100_run_load, the pages that hold low..high mapped at physical = virtual in page table 1 with
 * the image's ring, page table 1 as both normal and alternative table, PCR ring = the image's ring,
 * the registers set. A page outside low..high is not mapped: the program faults there instead of
 * running in empty memory (which pages a real segment covers beyond its words was not measured).
 * ND100_LOAD_ARMED, or ND100_LOAD_FAILED with why[]. */
Nd100LoadResult nd100_run_load_rt(const Nd100RtImage *img, char *why, size_t whyn);

/* Start the RT program on the CPU the calling thread works with again after its run ended, as
 * SINTRAN III does for an RT program marked REPEAT (a message reached a port whose wake-up bit it
 * set; nd-lang docs/measurements/xmsg-rt-xfprv-xfwak-2026-12-06.md, probe MONYJ): P := start, the
 * other registers and the memory as the run left them (the probe's letters went on from where the
 * last run stopped). No reset, no new load. ND100_LOAD_ARMED, or ND100_LOAD_FAILED with why[]. */
Nd100LoadResult nd100_run_restart_rt(uint16_t start, char *why, size_t whyn);

/* ---- A terminal's background memory: LOAD-BINARY, PLACE-BINARY, GOTO-USER ----
 * nd-lang docs/measurements/load-place-goto-2026-12-10.md: on lane 2 the three commands work in the
 * terminal's background memory, kept between commands (section 4). The host keeps a CPU for that
 * memory; these three calls work on the CPU the calling thread works with (cpu_bind). */

/* An empty memory on the CPU: the reset nd100_run_load does (memory 0, registers 0) and page tables
 * 1 and 2 as a :BPUN gets them, so a block lands at its own addresses. No program noted, the CPU
 * stopped. What a terminal's memory holds before its first program was not measured (lane 2 always
 * had one before). ND100_LOAD_HELD, or ND100_LOAD_FAILED with why[]. */
Nd100LoadResult nd100_run_load_empty(char *why, size_t whyn);

/* Write count words from address on through the page table the program fetches from (page table 1
 * after nd100_run_load_empty or a load), as S3CP's LODX (002406B) writes a block. No reset. 0, or -1
 * with why[]: a block past 177777B (what S3CP's CHKAD does with one was not measured), a page not
 * mapped. */
int nd100_run_place(uint16_t address, const uint16_t *words, uint32_t count, char *why, size_t whyn);

/* Arm the CPU at start with its memory and other registers as they are: LOAD-BINARY's start and
 * GOTO-USER (S3CP 070555B -> 014220B; what the start does to the other registers was not measured).
 * No program is noted: the caller notes one (nd100x_ndmon_program_loaded) if it wants.
 * ND100_LOAD_ARMED, or ND100_LOAD_FAILED with why[]. */
Nd100LoadResult nd100_run_start_at(uint16_t start, char *why, size_t whyn);

/* The registers P X T A D L S B of the CPU the calling thread works with, as a register block
 * holds them (after a run: P after the instruction it stopped at). */
void nd100_run_registers(uint16_t regs[8]);

/* How a run ended. */
typedef enum Nd100RunEnd {
    ND100_RUN_ENDED = 0,   /* the program's own end: MON 0B, 70B starting another, or the CPU
                            * stopped with no stop notice */
    ND100_RUN_MON_STOP,    /* a monitor call stopped it (Nd100RunResult.text says which) */
    ND100_RUN_ABORTED,     /* the caller's stop flag */
    ND100_RUN_LOAD_FAILED, /* nd100_run_program only: not loaded, or a held :BPUN (why[]) */
    ND100_RUN_FAULT,       /* a privileged or an illegal instruction, a page fault, a protect
                            * violation, memory out of range, or a monitor call that read or wrote
                            * memory the program does not have */
    ND100_RUN_INPUT_ENDED, /* the program waits for input and none can come any more */
    ND100_RUN_WATCHPOINT,  /* a debugger's watchpoint (--watch) */
    ND100_RUN_USER_BREAK   /* ESCAPE while the program waited in 1B, 310B or 503B: SINTRAN III prints
                            * USER BREAK AT and the address of that MON (Nd100RunResult.at); no
                            * dump (nd-lang docs/measurements/terminal-settings-program-end-2026-12-07.md) */
} Nd100RunEnd;

typedef struct Nd100RunRequest {
    struct MonSession *session; /* the session it runs in (NULL: the console session) */
    /* Called after every slice of 5000 instructions, on the running thread: the host's own
     * work between slices (the nd100x shell: keyboard, screens, telnet, the F12 menu). NULL:
     * none. */
    void (*tick)(void *host);
    void *host;
    volatile int *stop_flag;    /* set non-zero from any thread: the run ends (ABORTED).
                                 * ND100_RUN_STOP_DUMP: and a dump is written (a program that
                                 * hangs and is ended by somebody else). A
                                 * program that waits for input is woken by its console: set the
                                 * flag, then make the console's wait return. */
    /* The CPU's MON handler for the run. NULL: the nd100_mon glue for `session`, collecting
     * its stop notice into the result. The handler the CPU had is put back at the end. */
    CpuMonHandlerCtx mon_handler;
    void *mon_context;
    /* The glue mon_handler hands the calls to: how the run ended (program_ended, stop_text) is
     * read from it. Must be given with mon_handler: without it the end is not known, and the
     * run says so (ND100_RUN_MON_STOP with that text), and an input wait is tried again between
     * slices and never blocked. Not used when mon_handler is NULL. */
    Nd100MonGlue *mon_glue;
    /* Every ndmonlib call the library makes itself (the dump's steps) is made as
     * mon_enter(mon_host, fn, arg): the host runs fn(arg) on the thread that owns the SINTRAN state
     * and returns what fn returned. fn never waits. NULL: fn(arg) on the caller's thread. The same
     * as Nd500RunRequest has. */
    int (*mon_enter)(void *mon_host, int (*fn)(void *arg), void *arg);
    void *mon_host;
    /* The CPU to run on (cpu_new). nd100_run_execute and nd100_run_program bind it to the calling
     * thread, and at the end the one that was bound before; the calls bind it for themselves
     * (Nd100MonGlue.cpu). NULL: the one the thread works with. */
    Nd100Cpu *cpu;
} Nd100RunRequest;

#define ND100_RUN_STOP_DUMP 2 /* a value of *stop_flag */

/* How the dump of an ended program went (ndmonlib docs/dump-files.md): name ("EDI-001:DUMP") when
 * one was written, why when one should have been and was not; both empty when the ending makes
 * none, or without ndmonlib in the build. */
typedef struct Nd100DumpResult {
    char name[32];
    char why[200];
} Nd100DumpResult;

typedef struct Nd100RunResult {
    Nd100RunEnd end;
    char text[4096];            /* the stop notice, as the shell printed it on stderr */
    uint16_t at;                /* the address of the instruction that ended the run (the MON of a
                                 * stop or a user break, the faulting one); for the program's own end
                                 * and an abort: P after the run */
    uint16_t fault_pgs;         /* ND100_RUN_FAULT of a page fault (internal interrupt code 3, not a protect
                                 * violation or memory out of range): the page status register (PGS) then: bit 15 a fetch,
                                 * bits 9-0 page table << 6 | page (SINTRAN III's "Page number" of an RT program's
                                 * "Outside segment bounds" report); 0 for every other end */
    Nd100DumpResult dump;
} Nd100RunResult;

/* Run the loaded program until the CPU stops. Returns res->end. */
Nd100RunEnd nd100_run_execute(const Nd100RunRequest *req, Nd100RunResult *res);

/* Load and run: nd100_run_load (not verbose) then nd100_run_execute. A failed load, or a :BPUN
 * that is held (not an autostart image), gives ND100_RUN_LOAD_FAILED with why[] set. */
Nd100RunEnd nd100_run_program(const Nd100RunRequest *req, const char *path, Nd100RunResult *res,
                              char *why, size_t whyn);

/* ---- The machine a program runs on ------------------------------------------------------- */

/* What the machine is set up with before machine_init(). nd100x has one machine per process
 * (the devices, and the settings below for every CPU), so these are copied into globals; nothing
 * else is kept. With ND100X_CPU_LOCAL there are no devices: the settings are for the CPUs made after
 * it with cpu_new(), rtc_wall has no meaning and debugger_enabled is refused. */
typedef struct Nd100MachineSettings {
    CpuType cpu_type;       /* the CPU model; it decides which opcodes exist (VERSN, ND-110) */
    int memory_mb;          /* installed main memory, 1..16 MB */
    int mms_type;           /* paging system: 1 = MMS1 (4 page tables), 2 = MMS2 (16) */
    int fpp_bits;           /* floating point width: 48 (standard) or 32 (the option) */
    bool rtc_wall;          /* RTC time base: true = wall clock 20 ms, false = instruction ticks */
    bool debugger_enabled;  /* the DAP debugger thread */
    int debugger_port;
    /* Optional: called after the fields above are in force and before machine_init(), for a
     * caller that changes the CPU half of the machine itself (nd100x applies the [machine]
     * section of its .ini here, mc_apply_cpu). NULL: nothing. */
    void (*before_init)(void *context);
    void *before_init_context;
} Nd100MachineSettings;

/* The settings `nd100x --shell` uses with no .ini and no options: ND-100/CX, 4 MB, MMS2,
 * 48-bit FPP, wall-clock RTC, no debugger (port 4711), no hook. */
void nd100_run_machine_defaults(Nd100MachineSettings *s);

/* Put the settings in force and set the machine up (machine_init: drive tables, CPU, devices).
 * Returns 0, or -1 with why[] set: a setting out of range (nothing changed), or the machine
 * could not be set up. With ND100X_CPU_LOCAL: on one thread, before the others make CPUs, and refused
 * while there are any. */
int nd100_run_machine_start(const Nd100MachineSettings *s, char *why, size_t whyn);

/* Take the machine down again (machine_cleanup). With ND100X_CPU_LOCAL nothing: free the CPUs. */
void nd100_run_machine_stop(void);

/* An empty line, then reason in lines of at most 80 characters, each "[STOP] " and part of it, broken
 * at a space, each ending in a new line: the stop text a run gives back (Nd100RunResult.text). */
void nd100_run_stop_text(char *out, size_t size, const char *reason);

#ifdef __cplusplus
}
#endif

#endif /* ND100_RUN_H */
