/*
 * nd100_run.c - load and run one ND-100 program to its end, as a library call (nd100_run.h).
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * The loader is the shell's run_program_file (src/frontend/nd100x/nd100x_shell.c), moved here on
 * 2026-12-01 with its comments; its messages come back in why[] and the shell prints them as
 * before. The run loop is the machine loop of nd100x.c, with the host's own work between slices
 * given as a callback.
 */
#include "nd100_run.h"
#ifdef ND100X_WITH_NDMON
#include "nd100_dump.h"
#endif

#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "cpu_types.h"
#include "cpu_protos.h"
#include "machine_types.h"
#include "machine_protos.h"
#include "ndlib_types.h"
#include "ndlib_protos.h"

/* A stop text for res->text: an empty line, then the reason in lines of at most 80 characters, each
 * "[STOP] " and part of the reason (nd100x_stop_wrap), each ending in a new line. */
typedef struct StopText
{
    char *out;
    size_t size;
} StopText;

static void stop_text_line(void *arg, const char *s)
{
    StopText *t = (StopText *)arg;
    const size_t n = strlen(t->out);
    if (n + 1u < t->size)
    {
        (void)snprintf(t->out + n, t->size - n, "%s\n", s);
    }
}

void nd100_run_stop_text(char *out, size_t size, const char *reason)
{
    StopText t = {out, size};
    if (size == 0u)
    {
        return;
    }
    (void)snprintf(out, size, "\n");
    nd100x_stop_wrap(reason, stop_text_line, &t);
}

#ifdef ND100X_WITH_NDMON
#include <ndmon/mon.h> /* mon_nd100_error24, mon_nd100_program_end */
#include <ndmon/mon_error_text.h>
#include <ndmon/mon_file_table.h>
#include <ndmon/mon_host_files.h> /* mon_hf_stat */
#include <ndmon/mon_segments.h> /* mon_segment_by_number */
#include <ndmon/mon_session.h>
#include <ndmon/mon_terminal_state.h>
#include <ndmon/mon_types.h>
#endif

/* A plain file of 0 bytes, asked through the host's file entry (a file on an entered disc image
 * too, as ndlib_open_image reads it); false when it is not there or not plain. */
static bool image_is_empty(const char *path)
{
#ifdef ND100X_WITH_NDMON
    MonHostStat st;
    return mon_hf_stat(path, &st) == 0 && st.exists && st.is_plain && st.size == 0u;
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 0;
#endif
}

bool nd100_run_can_open(const char *path, char *why, size_t whyn)
{
    const char *reason = "";
    FILE *probe = ndlib_open_image(path, &reason);
    if (!probe)
    {
        snprintf(why, whyn, "Cannot open the program file: %s", reason);
        return false;
    }
    fclose(probe);
    return true;
}

/* The registers X T A D L B a :PROG and a reentrant subsystem start with: what the program before
 * on the terminal had at its MON 0, as SINTRAN III leaves them (lane 2, probe REGSA: nd-lang
 * docs/measurements/reentrant-subsystem-start-2026-12-09.md section 5; ndmonlib
 * mon_nd100_start_registers). When no program left any (after a log-in, or the first program),
 * the reset's 0 stays: lane 2 showed the command processor's own values there, which are not
 * modelled (ndmonlib BUGS M99). A :BPUN started by LOAD-BINARY gets them the same way: lane 2, PREGSA then
 * LOAD-BINARY F32-MAC-1628C, whose start 0 ran PREGSA's words still in memory and printed PREGSA's own end values
 * (nd-lang docs/measurements/lane-c-round10-2026-12-14.md section 1). */
static void start_registers(void)
{
    uint16_t r[6];
    if (nd100x_ndmon_start_registers(r) == 1)
    {
        gX = r[0];
        gT = r[1];
        gA = r[2];
        gD = r[3];
        gL = r[4];
        gB = r[5];
    }
}

Nd100LoadResult nd100_run_load(const char *path, bool verbose, Nd100Loaded *out, char *why,
                               size_t whyn)
{
    memset(out, 0, sizeof *out);
    why[0] = '\0';

    if (!cpu_bound())
    {
        snprintf(why, whyn, "Cannot load '%s': this thread works with no ND-100 CPU (cpu_bind)", path);
        return ND100_LOAD_FAILED;
    }

    /* Hard pre-check: program_load()/LoadBPUN() print an error but return 0 on
     * a failed fopen (STARTADDR stays 0), so their return value cannot be
     * trusted to gate execution. Verify the file is actually readable here so
     * we never arm the CPU on a file we could not open. */
    /* An empty :PROG: SINTRAN III's NO SUCH PAGE (error 22B), nothing loaded or reset. Lane 2,
     * MON lane low boot 8b (2026-12-25): CREATE-FILE ZQEMPTY:PROG,0, then ZQEMPTY at @, printed
     * NO SUCH PAGE and @ again. A :PROG shorter than its header and an empty :BPUN were not
     * measured: they keep the answers below. */
    const char *dot = strrchr(path, '.');
    if (dot && strcasecmp(dot, ".prog") == 0 && image_is_empty(path))
    {
#ifdef ND100X_WITH_NDMON
        (void)mon_error_text(022u, why, whyn);
#else
        snprintf(why, whyn, "NO SUCH PAGE");
#endif
        return ND100_LOAD_FAILED;
    }
    if (!nd100_run_can_open(path, why, whyn))
    {
        return ND100_LOAD_FAILED;
    }

    /* Each program starts on the CPU as a fresh start leaves it: registers 0, paging off, PCR 0,
     * new empty page tables. Without this a 2-bank :PROG left paging on and its page tables
     * behind (machine_prog_map_two_bank), and the next 1-bank program ran through them.
     * The memory is kept: on lane 2 (SINTRAN III VSX/500 L on nd100x, nd-lang probes FL1, FL2, RD1,
     * RD2, PP1, PP2, docs/measurements/test-system-layout-2026-12-13.md lane C round 4) a :PROG found
     * in both banks, outside the words its file loads, what the programs before it on the terminal
     * left. A new terminal memory is nd100_run_load_empty (zero, as lane 2 gave the first program of a
     * log-in). cpu_reset_keep_memory() also arms the CPU (CPU_RUNNING), so the run mode the caller had
     * is put back: only a successful load below arms the CPU. */
    const CPURunMode mode_before = cpu_get_run_mode();
    cpu_reset_keep_memory();
    cpu_set_run_mode(mode_before);
    nd100x_ndmon_reentrant_forget(); /* 323B: no reentrant segment in the cleared memory */

    /* Determine file type by extension. */
    const char *ext = strrchr(path, '.');
    out->is_prog = (ext && strcasecmp(ext, ".prog") == 0);

    if (out->is_prog)
    {
        /* SINTRAN :PROG loadable image. program_load() writes the Bank 1 image
         * and sets STARTADDR to the real entry; the entry also comes from the
         * header via GetLastPROGHeader(). :PROG has no BPUN-style action field -
         * it always autostarts at its start address. */
        if (machine_program_load(BOOT_PROG, 0, path, verbose, 0, false) < 0)
        {
            const char *short_file = prog_last_error();
            /* SINTRAN III's own answers (prog_load, load_prog.c): error 325B WRONG FORMAT IN FILE
             * and error 22B NO SUCH PAGE, the text alone, as S3CP prints them on lane 2 */
            const unsigned sintran_error = strcmp(short_file, PROG_WRONG_FORMAT_TEXT) == 0   ? 0325u
                                           : strcmp(short_file, PROG_NO_SUCH_PAGE_TEXT) == 0 ? 022u
                                                                                             : 0u;
            if (sintran_error != 0u)
            {
#ifdef ND100X_WITH_NDMON
                (void)mon_error_text(sintran_error, why, whyn);
#else
                snprintf(why, whyn, "%s", short_file);
#endif
                return ND100_LOAD_FAILED;
            }
            snprintf(why, whyn, "Could not load the :PROG file - not running.%s%s%s",
                     short_file[0] ? " " : "", short_file, short_file[0] ? "." : "");
            return ND100_LOAD_FAILED;
        }
        PROG_Header phdr;
        if (!prog_get_last_header(&phdr))
        {
            snprintf(why, whyn, "Could not read :PROG header - not running.");
            return ND100_LOAD_FAILED;
        }
        /* Every :PROG gets page tables 1 and 2, as SINTRAN gives a background program
         * (machine_prog_map_two_bank, machine.c, has the sources). Bank 2 of a two-bank
         * file is put in the second 64K words of physical memory, over what earlier 2-bank
         * programs left there; a one-bank file gets page table 2 = page table 1 (see machine.c). A file whose header asks for a Bank 2 it
         * does not hold is started as a 1-bank file, with SINTRAN's warning 310B in
         * out->notice (machine_prog_map_two_bank returns 1). */
        const int mapped = machine_prog_map_two_bank(path, ND100_RUN_BANK2_PHYS_BASE, verbose);
        if (mapped < 0)
        {
            const char *short_file = prog_last_error();
            snprintf(why, whyn, "Could not load Bank 2 of the :PROG file - not running.%s%s%s",
                     short_file[0] ? " " : "", short_file, short_file[0] ? "." : "");
            return ND100_LOAD_FAILED;
        }
        out->two_bank = phdr.twoBank;
        if (mapped == 1)
        {
            /* The header asks for a Bank 2 and the file holds no page of it: SINTRAN III starts
             * the program as a 1-bank program and prints warning 310B with MON 64B
             * (prog_load_bank2, load_prog.c). The caller prints the notice. */
            out->two_bank = false;
#ifdef ND100X_WITH_NDMON
            /* SINTRAN III's text for 310B, from ndmonlib (nd-lang docs/ndmon-to-ndmonlib-2026-12-19.md) */
            (void)mon_error_text(0310u, out->notice, sizeof out->notice);
#else
            snprintf(out->notice, sizeof out->notice, "%s", PROG_BANK2_NOT_ON_FILE_TEXT);
#endif
        }
        out->first_bank2 = phdr.firstBank2;
        out->last_bank2 = phdr.lastBank2;
        out->start = phdr.startAddress;
        gPC = phdr.startAddress;
        nd100x_ndmon_program_loaded(path, phdr.startAddress);
        start_registers();
        cpu_set_run_mode(CPU_RUNNING);
        return ND100_LOAD_ARMED;
    }

    /* Otherwise treat as :BPUN. The fopen pre-check above guards the file-not-found case; a
     * genuinely corrupt image makes the load fail. */
    if (machine_program_load(BOOT_BPUN, 0, path, verbose, 0, false) < 0)
    {
        snprintf(why, whyn, "Could not load the :BPUN file - not running.");
        return ND100_LOAD_FAILED;
    }

    /* The program starts at hdr.boot, the address the bootstrap of the preamble jumps through
     * when it has read the block (load_bpun.c). hdr.start is the bootstrap itself, which reads
     * the paper tape with IOX. Measured under SINTRAN III VSX/500 L on nd100x (lane 2):
     * @LOAD-BINARY of a file whose bootstrap lies at 164316B and whose address is 000100B, with
     * one program at 0 and another at 100B, ran the one at 100B; @GOTO-USER 164316 after
     * @PLACE-BINARY MAC-1415C:BPUN stopped with PRIVILEGED INSTRUCTION at 164352B, the
     * bootstrap's IOX (nd-lang docs/measurements/sintranx-stops-2026-12-02.md).
     * The "action" field controls autostart: 0 starts the program, otherwise the CPU stays in
     * OPCOM (halted) with P at the start address. */
    BPUN_Header hdr;
    if (!bpun_get_last_header(&hdr))
    {
        snprintf(why, whyn, "Could not read BPUN header - not running.");
        return ND100_LOAD_FAILED;
    }

    /* A BPUN with an empty preamble (only NUL bytes before '!') has no start address in it;
     * hdr.start is then 0 by default, not a value from the file. Starting there ran
     * DMAC-1915G through empty memory. Refuse by name instead; the caller words it (the
     * numbers are printed in its radix): first_bank2/last_bank2 carry the loaded range. */
    if (!hdr.hasStart)
    {
        out->no_start = true;
        out->first_bank2 = hdr.address;
        out->last_bank2 = (uint16_t)(hdr.address + hdr.count - 1u);
        snprintf(why, whyn, "The :BPUN file gives no start address (empty preamble), not running.");
        return ND100_LOAD_FAILED;
    }

    /* Page tables 1 and 2 as a :PROG gets them: SINTRAN III places a :BPUN in the same
     * background segment. With paging off a program in 177400B..177777B (FMAC-1408D:BPUN starts
     * at 177777B) would be fetched from the page-table shadow memory instead. Measured on lane 2:
     * @LOAD-BINARY of a file that starts at 177770B ran from there (TBOOT2, the note above). */
    if (machine_prog_map_two_bank(NULL, ND100_RUN_BANK2_PHYS_BASE, verbose) < 0)
    {
        snprintf(why, whyn, "Could not set up page tables for the :BPUN file - not running.");
        return ND100_LOAD_FAILED;
    }

    out->start = hdr.boot;
    out->action = hdr.action;
    start_registers();
    gPC = hdr.boot;
    nd100x_ndmon_program_loaded(path, hdr.boot);

    if (hdr.action != 0)
    {
        /* Non-autostart image: leave the CPU halted with P = start, like a
         * real ND-100 would sit in OPCOM. */
        cpu_set_run_mode(CPU_STOPPED);
        return ND100_LOAD_HELD;
    }
    cpu_set_run_mode(CPU_RUNNING);
    return ND100_LOAD_ARMED;
}

Nd100LoadResult nd100_run_load_reentrant(const char *name, unsigned segment, uint16_t start,
                                         Nd100Loaded *out, char *why, size_t whyn)
{
    memset(out, 0, sizeof *out);
    why[0] = '\0';
    if (!cpu_bound())
    {
        snprintf(why, whyn, "Cannot start subsystem %s: this thread works with no ND-100 CPU (cpu_bind)", name);
        return ND100_LOAD_FAILED;
    }
    /* The reset of nd100_run_load: registers 0, paging off, memory cleared, the run mode kept. */
    const CPURunMode mode_before = cpu_get_run_mode();
    cpu_reset();
    cpu_set_run_mode(mode_before);
    nd100x_ndmon_reentrant_forget();
    /* The program's own pages, empty, in page tables 1 and 2 as for a two-bank :PROG (the second
     * 64K words of physical memory for Bank 2); the segment's pages are entered over them. Pages the
     * segment does not cover stay these empty own pages (ndmonlib: not measured). */
    if (machine_prog_map_two_bank(NULL, ND100_RUN_BANK2_PHYS_BASE, false) < 0)
    {
        snprintf(why, whyn, "Could not set up page tables for subsystem %s - not running.", name);
        return ND100_LOAD_FAILED;
    }
    nd100x_ndmon_program_loaded(name, start);
    char reason[300];
    if (nd100x_ndmon_reentrant_enter(segment, reason, sizeof reason) != 0)
    {
        snprintf(why, whyn, "Could not start subsystem %s - not running. %s", name, reason);
        return ND100_LOAD_FAILED;
    }
    /* The page-table setting and status bit 0 (PTM) of a subsystem start. Lane 2 (SINTRAN III VSX/500 L on nd100x,
     * nd-lang MON lane low, boots 57 and 59: BACKUP-SYSTEM-I from the FORTRAN500 pack, stopped at its first
     * instruction 171201B and at 171206B on level 1): PCR 004404B, page table 1, alternative page table 2, ring 0,
     * and status 170545B / 170641B, bit 0 set. So its data reads go through page table 2: the indirect read of
     * 171160B gave 0 there, not the segment's own 3, and the program went to 171341B with no MON 34B and no open.
     * BACKUP-SYSTEM-I's segment 130B has 170B pages at LOGAD 100B, so it reaches page table 2 (a second bank,
     * mon_nd100_reentrant_enter enters its pages 100B-167B there). That is the start a 2-bank :PROG with its Bank 2
     * loaded gets (machine_prog_set_start_map). A subsystem whose segment stays inside page table 1 keeps the
     * 1-bank start (PT 1 for both fields, PTM 0): no lane-2 stop has read the PCR of one, and the one-bank and
     * two-page probe subsystems (MONSV, MONST: a word written through an indirect address read back) ran with it.
     * What SINTRAN's page table 2 maps at each page at this start was not read (the debugger reaches no page-table
     * words); the pages are left as machine_prog_map_two_bank and mon_nd100_reentrant_enter make them. The D and B
     * a subsystem starts with still differ from lane 2 (BUGS.md: a reentrant subsystem starts with other D and B). */
#ifdef ND100X_WITH_NDMON
    const MonSegment *const seg = mon_segment_by_number(segment);
    const bool second_bank = seg != NULL && seg->logad >= 0100u && (seg->logad - 0100u) + seg->pages > 0100u;
#else
    const bool second_bank = false; /* not reached: with no ndmonlib nd100x_ndmon_reentrant_enter refuses above */
#endif
    machine_prog_set_start_map(second_bank);
    start_registers();
    out->is_prog = true;
    out->two_bank = true;
    out->start = start;
    gPC = start;
    cpu_set_run_mode(CPU_RUNNING);
    return ND100_LOAD_ARMED;
}

Nd100LoadResult nd100_run_load_rt(const Nd100RtImage *img, char *why, size_t whyn)
{
    why[0] = '\0';
    if (!cpu_bound())
    {
        snprintf(why, whyn, "Cannot load an RT program: this thread works with no ND-100 CPU (cpu_bind)");
        return ND100_LOAD_FAILED;
    }
    if (img == NULL || img->words == NULL || img->low > img->high || img->high > 0xFFFFu || img->ring > 3u)
    {
        snprintf(why, whyn, "Cannot load an RT program: no words, or a range or ring out of bounds");
        return ND100_LOAD_FAILED;
    }
    const CPURunMode mode_before = cpu_get_run_mode();
    cpu_reset();
    cpu_set_run_mode(mode_before);
    nd100x_ndmon_reentrant_forget();

    if (img->words2 != NULL)
    {
        if (machine_rt_map_two_segments(img->words, img->low, img->high, img->fetch_only1, img->words2, img->low2,
                                        img->high2, img->npit, img->apit, img->ring, ND100_RUN_BANK2_PHYS_BASE) != 0)
        {
            snprintf(why, whyn, "Cannot map the RT program's two segments (page tables, ranges or memory)");
            return ND100_LOAD_FAILED;
        }
    }
    else if (machine_rt_map_segment(img->words, img->low, img->high, img->ring) != 0)
    {
        snprintf(why, whyn, "Cannot map the RT program's segment");
        return ND100_LOAD_FAILED;
    }
    gPC = img->regs[0];
    gX = img->regs[1];
    gT = img->regs[2];
    gA = img->regs[3];
    gD = img->regs[4];
    gL = img->regs[5];
    gB = img->regs[7];
    cpu_set_run_mode(CPU_RUNNING);
    return ND100_LOAD_ARMED;
}

Nd100LoadResult nd100_run_restart_rt(uint16_t start, char *why, size_t whyn)
{
    why[0] = '\0';
    if (!cpu_bound())
    {
        snprintf(why, whyn, "Cannot start an RT program again: this thread works with no ND-100 CPU (cpu_bind)");
        return ND100_LOAD_FAILED;
    }
    gPC = start;
    cpu_set_run_mode(CPU_RUNNING);
    return ND100_LOAD_ARMED;
}

Nd100LoadResult nd100_run_load_empty(char *why, size_t whyn)
{
    why[0] = '\0';
    if (!cpu_bound())
    {
        snprintf(why, whyn, "Cannot set up an empty memory: this thread works with no ND-100 CPU (cpu_bind)");
        return ND100_LOAD_FAILED;
    }
    /* The reset nd100_run_load does (memory 0, registers 0, new page tables), and the page tables a
     * :BPUN gets there (machine_prog_map_two_bank with no file: page table 1 physical = virtual,
     * page table 2 the zeroed second 64K words). The CPU is left stopped: nothing is armed. */
    cpu_reset();
    cpu_set_run_mode(CPU_STOPPED);
    nd100x_ndmon_reentrant_forget();
    if (machine_prog_map_two_bank(NULL, ND100_RUN_BANK2_PHYS_BASE, false) < 0)
    {
        snprintf(why, whyn, "Could not set up page tables for an empty memory.");
        return ND100_LOAD_FAILED;
    }
    return ND100_LOAD_HELD;
}

int nd100_run_place(uint16_t address, const uint16_t *words, uint32_t count, char *why, size_t whyn)
{
    why[0] = '\0';
    if (!cpu_bound())
    {
        snprintf(why, whyn, "Cannot place words: this thread works with no ND-100 CPU (cpu_bind)");
        return -1;
    }
    if (words == NULL && count != 0u)
    {
        snprintf(why, whyn, "Cannot place words: none given");
        return -1;
    }
    if ((uint32_t)address + count > 0x10000u)
    {
        snprintf(why, whyn, "a block of %u words at %oB runs past address 177777B", (unsigned)count,
                 (unsigned)address);
        return -1;
    }
    for (uint32_t i = 0; i < count; i++)
    {
        /* through the page table the program fetches from (PT field of the current level's PCR),
         * trap-free; -1 when the page is not mapped */
        if (Dbg_WriteVirtualMemoryISpace_PIL(address + i, words[i], -1) != 0)
        {
            snprintf(why, whyn, "address %oB is not mapped", (unsigned)(address + i));
            return -1;
        }
    }
    return 0;
}

Nd100LoadResult nd100_run_start_at(uint16_t start, char *why, size_t whyn)
{
    why[0] = '\0';
    if (!cpu_bound())
    {
        snprintf(why, whyn, "Cannot start: this thread works with no ND-100 CPU (cpu_bind)");
        return ND100_LOAD_FAILED;
    }
    /* SINTRAN III L07 at every LOAD-BINARY start (NDInsight tools/sintran-segment-carver/versions/
     * L-VSX-500/re/CARVE-ANSWER-LOAD-BINARY-START-STATE-2026-12-25.md): LOAD (S3CP 071022) stores
     * 004214 in BACTP and clears status bit 0 (PTM) in ESCBL; XSETU (013571) loads PCR := BACTP
     * AND 077777: page table 1 for both fields, ring 0, whatever the program before used. X, T, A,
     * D, L and B are not written: LRB takes them from ESCBL as the previous program left it. Without
     * this FTN-2090H after PED ran with PED's APT = 2 and read its data as zeros. GOTO-USER
     * starts here too; that SINTRAN takes it through XSETU as well was not checked (the page reads
     * LOAD-BINARY only). */
    machine_prog_set_start_map(false);
    gPC = start;
    cpu_set_run_mode(CPU_RUNNING);
    return ND100_LOAD_ARMED;
}

void nd100_run_registers(uint16_t regs[8])
{
    regs[0] = gPC;
    regs[1] = gX;
    regs[2] = gT;
    regs[3] = gA;
    regs[4] = gD;
    regs[5] = gL;
    regs[6] = g_reg->reg[gPIL][_STS];
    regs[7] = gB;
}

/* The host's stop flag, which any thread may set. */
static bool stop_asked(const Nd100RunRequest *req)
{
    return req->stop_flag && __atomic_load_n(req->stop_flag, __ATOMIC_ACQUIRE);
}

/* The run's MON handler: the host's (or the glue) first, then, when the call waits for input,
 * the wait on this thread, the one that runs the program. The host's thread for the monitor
 * calls has returned by then and serves other programs meanwhile. The call is not committed;
 * the CPU makes the MON again afterwards. The host ends a wait by setting stop_flag and making
 * the console's wait return. */
typedef struct RunMon
{
    const Nd100RunRequest *req;
    Nd100MonGlue *glue; /* the glue the calls go to; NULL: a host handler without mon_glue */
    bool aborted;       /* the stop flag was set at a wait */
} RunMon;

static void run_mon_call(void *context, uint16_t mon_number)
{
    RunMon *r = (RunMon *)context;
    if (r->req->mon_handler)
    {
        r->req->mon_handler(r->req->mon_context, mon_number);
    }
    else
    {
        nd100_mon_glue_call(r->glue, mon_number);
    }
#ifdef ND100X_WITH_NDMON
    if (r->glue && r->glue->call_wait.pending && cpu_get_run_mode() != CPU_SHUTDOWN)
    {
        /* A call's own wait. The stop flag is looked at before it too: a host that set it moves
         * the wait's counter as well, so one set later is not lost. */
        MonWaitResult w = MON_WAIT_ABORTED;
        if (!stop_asked(r->req))
        {
            cpu_debugger_wait_begin();
            w = mon_wait_make(&r->glue->call_wait);
            cpu_debugger_wait_end(r->req->stop_flag);
        }
        if (stop_asked(r->req) || (w != MON_WAIT_WOKEN && w != MON_WAIT_TIMEOUT))
        {
            r->aborted = true;
            cpu_set_run_mode(CPU_SHUTDOWN);
        }
        return;
    }
#endif
    if (r->glue == NULL || r->glue->wait == NULL || cpu_get_run_mode() == CPU_SHUTDOWN)
    {
        return;
    }
    cpu_debugger_wait_begin();
    const int got = r->glue->wait(r->glue->wait_context);
    cpu_debugger_wait_end(r->req->stop_flag);
    r->glue->wait = NULL;
    if (stop_asked(r->req))
    {
        r->aborted = true;
        cpu_set_run_mode(CPU_SHUTDOWN);
    }
    else if (!got)
    {
        nd100_mon_glue_input_ended(r->glue);
    }
}

/*
 * A privileged stop at an IOT 161000B-161177B: SINTRAN III's level-14 handler for a privileged
 * instruction (IIC06) reads the instruction and, "IF 177600/\D=161000 THEN T:=177/\D; GO FAR MONCALL
 * FI % IF 161XXX THEN MONCALL"; any other privileged instruction ends the program (NDInsight
 * SINTRAN/OS/13-INT14-HANDLER-DETAILED.md section 7.7). Measured on SINTRAN III VSX/500 L (nd-lang
 * lane 2), QED-1644L: its W command opens the file with IOT 161042B (A = the file name, T = 2) and,
 * when that fails, gives IOT 161064B (A = 76B; SINTRAN printed FILE ALREADY EXISTS) and IOT 161043B
 * (T = 177777B). The rule is the CPU's privileged one: paging on and ring 0 or 1 (with paging off an
 * IOT is an I/O instruction). True when it was one: the call has been made, P is after the IOT and
 * the program goes on (or stops, as the call left it). This was in the CPU's instruction code before
 * (nd-lang docs/ndmon-to-ndmonlib-2026-12-19.md step F).
 */
static bool run_iot_monitor_call(RunMon *run_mon)
{
    uint16_t p = 0, instr = 0;
    if (!cpu_get_privileged_stop(&p, &instr) || (instr & 0177600u) != 0161000u)
    {
        return false;
    }
    cpu_privileged_stop_restart();
    run_mon_call(run_mon, (uint16_t)(instr & 0177u));
    return true;
}

#ifdef ND100X_WITH_NDMON
/* ---- The dump (nd100_dump.h) ---- */

typedef struct RunDump
{
    const Nd100RunRequest *req;
    MonDump *dump;
    MonDumpResult result;
} RunDump;

static int run_dump_begin(void *arg)
{
    RunDump *a = (RunDump *)arg;
    return mon_dump_begin(a->dump, a->req->session, &a->result);
}

static int run_dump_piece(void *arg)
{
    RunDump *a = (RunDump *)arg;
    return mon_dump_write_piece(a->dump, &a->result);
}

static int run_dump_end(void *arg)
{
    RunDump *a = (RunDump *)arg;
    mon_dump_end(a->dump, &a->result);
    return 0;
}

static int run_mon(const Nd100RunRequest *req, int (*fn)(void *arg), void *arg)
{
    return req->mon_enter ? req->mon_enter(req->mon_host, fn, arg) : fn(arg);
}

/* A protect violation the CPU stopped at, given to SINTRAN III's level 14 routine as ndmonlib has
 * it (nd100_mon_glue_protect_violation): a write into a page of the program's reentrant segment
 * gives the program its own copy of the page and the instruction runs again (lane 2, nd-lang probes
 * MONSO3 and MONSO4). On the thread that owns the SINTRAN state. */
typedef struct RunFault
{
    Nd100MonGlue *glue;
    uint16_t pgs;
    int result;
    char why[200];
} RunFault;

static int run_fault_call(void *arg)
{
    RunFault *f = (RunFault *)arg;
    f->result = nd100_mon_glue_protect_violation(f->glue, f->pgs, f->why, sizeof f->why);
    return 0;
}

/* A page fault the CPU stopped at, given to ndmonlib's level 14 routine (nd100_mon_glue_page_fault),
 * on the thread that owns the SINTRAN state. */
typedef struct RunPageFault
{
    Nd100MonGlue *glue;
    uint16_t pgs;
    uint16_t at;
    int result;
    char text[160];
    char why[200];
} RunPageFault;

static int run_page_fault_call(void *arg)
{
    RunPageFault *f = (RunPageFault *)arg;
    f->result = nd100_mon_glue_page_fault(f->glue, f->pgs, f->at, f->text, sizeof f->text, f->why, sizeof f->why);
    return 0;
}

/* run_mon under another name, for the run loop, whose own variable is called run_mon */
static int run_mon_enter(const Nd100RunRequest *req, int (*fn)(void *arg), void *arg)
{
    return run_mon(req, fn, arg);
}

/* true: taken, the program goes on; false: the program stops as before, with why (when not empty)
 * added to its stop text. */
static bool run_fault_taken(const Nd100RunRequest *req, Nd100MonGlue *glue, char *why, size_t why_max)
{
    uint16_t p = 0;
    uint32_t address = 0;
    if (glue == NULL || cpu_get_memory_fault_stop(&p, &address) != (1u << 2u))
    {
        return false;
    }
    RunFault f;
    memset(&f, 0, sizeof f);
    f.glue = glue;
    f.pgs = cpu_get_memory_fault_pgs();
    if (run_mon(req, run_fault_call, &f) != 0)
    {
        snprintf(why, why_max, "the kernel thread did not take the fault");
        return false;
    }
    if (f.result == 1)
    {
        cpu_memory_fault_restart();
        return true;
    }
    if (f.result < 0)
    {
        snprintf(why, why_max, "%s", f.why);
    }
    return false;
}

/* The CPU's part and the bytes on this thread; the session's part and the writing, a piece at a
 * time, where the host runs the ndmonlib calls. Nothing here changes how the run ended. */
static void run_dump(const Nd100RunRequest *req, Nd100RunResult *res, uint16_t at)
{
    RunDump a = {req, mon_dump_new(MON_DUMP_KIND_ND100), {"", ""}};
    if (!a.dump)
    {
        snprintf(res->dump.why, sizeof res->dump.why, "no memory for it");
        return;
    }
    nd100_dump_cpu(a.dump, res, at);
    int r = run_mon(req, run_dump_begin, &a);
    if (r == 0)
    {
        r = mon_dump_assemble(a.dump, &a.result);
    }
    while (r == 0)
    {
        r = run_mon(req, run_dump_piece, &a) == 1 ? 0 : 1;
    }
    (void)run_mon(req, run_dump_end, &a);
    mon_dump_free(a.dump);
    snprintf(res->dump.name, sizeof res->dump.name, "%s", a.result.name);
    snprintf(res->dump.why, sizeof res->dump.why, "%s", a.result.why);
}
#endif

#ifdef ND100X_WITH_NDMON
/* The end of the program as SINTRAN III does it (ndmonlib mon_nd100_program_end, nd-lang
 * docs/ndmon-to-ndmonlib-2026-12-19.md): after an ESCAPE (USER BREAK in a wait, or the host's stop flag, which
 * is how a host stops a computing program on ESCAPE, ndmonlib BUGS M82) the next program of the terminal starts
 * with the stopped program's registers (lane 2, nd-lang probe REGSW; ndmonlib BUGS M99), P X T A D L S B as the
 * CPU holds them; every end puts the terminal's echo (3B) and break (4B) strategies back (nd-lang
 * docs/measurements/terminal-settings-program-end-2026-12-07.md). On the thread that makes the ndmonlib calls. */
typedef struct RunProgramEnd
{
    const Nd100RunRequest *req;
    bool escape;
    uint16_t w[8];
} RunProgramEnd;

static int run_program_end_call(void *arg)
{
    const RunProgramEnd *e = (const RunProgramEnd *)arg;
    MonSession *const before = mon_session_serve(e->req->session ? e->req->session : &mon_system()->console);
    mon_nd100_program_end(e->escape ? e->w : NULL);
    (void)mon_session_serve(before);
    return 0;
}

static void run_program_end(const Nd100RunRequest *req, bool escape)
{
    RunProgramEnd e = {req, escape, {gPC, gX, gT, gA, gD, gL, gSTSr, gB}};
    (void)run_mon(req, run_program_end_call, &e);
}

/* The run ended with SINTRAN III's ERROR 24 line (PRIVILEGED or ILLEGAL INSTRUCTION): the line and the note
 * for the next program's 321B function 7 come from ndmonlib (mon_nd100_error24). On the thread that makes
 * the ndmonlib calls. */
typedef struct RunError24
{
    const Nd100RunRequest *req;
    MonNd100Error24 kind;
    uint16_t at;
    char *text;
    size_t text_max;
} RunError24;

static int run_error24_call(void *arg)
{
    const RunError24 *e = (const RunError24 *)arg;
    MonSession *const before = mon_session_serve(e->req->session ? e->req->session : &mon_system()->console);
    const int r = mon_nd100_error24(e->kind, e->at, e->text, e->text_max);
    (void)mon_session_serve(before);
    return r;
}

static void run_error24(const Nd100RunRequest *req, MonNd100Error24 kind, uint16_t at, char *text, size_t text_max)
{
    RunError24 e = {req, kind, at, text, text_max};
    if (run_mon(req, run_error24_call, &e) != 0)
    {
        snprintf(text, text_max, "\nnd100_run: ndmonlib gave no ERROR 24 line (kind %d)\n", (int)kind);
    }
}

/* ESCAPE with a 300B handler on, or the LOCAL character with a 276B handler on, typed while the program
 * computes, in no MON call: the program goes on at the handler with A 4, T 4214B, X the handler, L 177777B,
 * D and B its own, as in a wait (nd-lang probes EUSLE and LOCFF on lane 2; ndmonlib BUGS.md M84). Asked
 * after each slice, on the thread that makes the ndmonlib calls. */
typedef struct RunPoll
{
    const Nd100RunRequest *req;
    MonContext ctx;
} RunPoll;

static int run_poll_handler(void *arg)
{
    RunPoll *p = (RunPoll *)arg;
    MonSession *const before =
        mon_session_serve(p->req->session ? p->req->session : &mon_system()->console);
    const int to = mon_console_computing_to_handler(&p->ctx);
    (void)mon_session_serve(before);
    return to;
}

/* After a slice: 1 and the program's registers and P set for its handler, else 0. */
static int run_poll(const Nd100RunRequest *req, Nd100MonGlue *glue)
{
    RunPoll poll;
    memset(&poll, 0, sizeof poll);
    poll.req = req;
    /* This host sets B from escape_b (below), so ndmonlib may give the ESC restart after 60B 15B while
     * the program computes (ndmonlib MonContext.escape_b_host, BUGS.md M190, probe MR15E on lane 2). */
    poll.ctx.escape_b_host = 1;
    if (run_mon(req, run_poll_handler, &poll) != 1)
    {
        return 0;
    }
    if (poll.ctx.halt_requested)
    {
        /* ndmonlib stopped the program by name: the registers are not set for a handler, so the
         * program is not sent on (it would go on at P 0). */
        if (glue != NULL)
        {
            const char *why = poll.ctx.halt_reason ? poll.ctx.halt_reason : "stopped";
            nd100_mon_glue_stop_named(glue, why);
        }
        else
        {
            cpu_set_run_mode(CPU_SHUTDOWN);
        }
        return 0;
    }
    gA = poll.ctx.escape_a;
    gT = poll.ctx.escape_t;
    gX = poll.ctx.escape_x;
    gL = poll.ctx.escape_l;
    if (poll.ctx.escape_set_d)
    {
        gD = poll.ctx.escape_d;   /* ESCAPE in MONED: D as ETCI left it (ndmonlib MonContext.escape_set_d) */
    }
    if (poll.ctx.escape_set_b)
    {
        /* the ESC restart after 60B 15B: B of the last 60B (MonContext.escape_set_b) */
        gB = poll.ctx.escape_b;
    }
    gPC = poll.ctx.escape_p;
    return 1;
}
#endif

/* The end of every run: the ending, its dump, and the handler the CPU had. `at`: address of the
 * instruction that ended the program. */
static Nd100RunEnd run_finish(const Nd100RunRequest *req, Nd100RunResult *res, Nd100RunEnd end,
                              uint16_t at, CpuMonHandlerCtx handler_before, void *context_before)
{
    res->end = end;
    res->at = at;
#ifdef ND100X_WITH_NDMON
    /* A host handler without its glue: the program's own end cannot be told from a stop. */
    const bool known = !req->mon_handler || req->mon_glue;
    const bool asked = req->stop_flag &&
                       __atomic_load_n(req->stop_flag, __ATOMIC_ACQUIRE) == ND100_RUN_STOP_DUMP;
    if (end == ND100_RUN_FAULT || (end == ND100_RUN_MON_STOP && known) ||
        (end == ND100_RUN_ABORTED && asked))
    {
        run_dump(req, res, at);
    }
    /* After ESCAPE the registers are kept for the next program; every end puts the terminal's echo and
     * break strategies back (ndmonlib BUGS.md M82). */
    run_program_end(req, end == ND100_RUN_USER_BREAK || end == ND100_RUN_ABORTED);
#else
    (void)req;
    (void)at;
#endif
    cpu_set_mon_handler_ctx(handler_before, context_before);
    return end;
}

/* On the CPU the calling thread works with. */
static Nd100RunEnd run_bound(const Nd100RunRequest *req, Nd100RunResult *res)
{
    memset(res, 0, sizeof *res);

    void *context_before = NULL;
    const CpuMonHandlerCtx handler_before = cpu_get_mon_handler_ctx(&context_before);
    Nd100MonGlue glue;
    memset(&glue, 0, sizeof glue);
    glue.session = req->session;
    glue.collect_stop = 1;
    RunMon run_mon = {req, req->mon_handler ? req->mon_glue : &glue, false};
    cpu_set_mon_handler_ctx(run_mon_call, &run_mon);
#ifdef ND100X_WITH_NDMON
    if (run_mon.glue)
    {
        run_mon.glue->cpu = cpu_bound();
        run_mon.glue->fault = 0;
        run_mon.glue->user_break = 0;
        memset(&run_mon.glue->call_wait, 0, sizeof run_mon.glue->call_wait);
        run_mon.glue->call_wait.makes_waits = 1;
        run_mon.glue->call_wait.stop = req->stop_flag;
    }
#endif

    /* SINTRAN III ends a program that runs a privileged instruction (lane 2, 2026-12-02:
     * MACM-1718K:BPUN, "ERROR * 15B:44B ... Privileged instruction"). */
    cpu_set_privileged_stop(true);

    /* The machine loop of nd100x.c: a slice, then the host's work, until the CPU stops. The
     * mode is read after the slice, as there, so the host's work runs once more after the
     * slice in which the program ended. */
    Nd100RunEnd end = ND100_RUN_ENDED;
    CPURunMode run_mode = cpu_get_run_mode();
    char fault_why[200] = "";
    while (run_mode != CPU_SHUTDOWN)
    {
        machine_run(5000);
        run_mode = cpu_get_run_mode();
        /* an IOT 161000B-161177B: the monitor call, as SINTRAN's level 14 runs it */
        while (run_mode == CPU_SHUTDOWN && !run_mon.aborted && run_iot_monitor_call(&run_mon))
        {
            run_mode = cpu_get_run_mode();
        }
#ifdef ND100X_WITH_NDMON
        if (run_mode == CPU_SHUTDOWN && !run_mon.aborted && !stop_asked(req) &&
            run_fault_taken(req, run_mon.glue, fault_why, sizeof fault_why))
        {
            run_mode = cpu_get_run_mode();
        }
#endif
#ifdef ND100X_WITH_NDMON
        if (run_mode != CPU_SHUTDOWN)
        {
            (void)run_poll(req, run_mon.glue);
        }
#endif
        if (req->tick)
        {
            req->tick(req->host);
        }
        if (run_mon.aborted)
        {
            end = ND100_RUN_ABORTED;
        }
        else if (stop_asked(req) && run_mode != CPU_SHUTDOWN)
        {
            cpu_set_run_mode(CPU_SHUTDOWN);
            run_mode = CPU_SHUTDOWN;
            end = ND100_RUN_ABORTED;
        }
    }

#ifdef ND100X_WITH_NDMON
    if (run_mon.glue)
    {
        run_mon.glue->call_wait.makes_waits = 0;
    }
#endif

    uint16_t priv_p = 0, priv_instr = 0;
    const bool priv = cpu_get_privileged_stop(&priv_p, &priv_instr);
    uint16_t illegal_p = 0;
    const bool illegal = cpu_get_illegal_stop(&illegal_p);
    uint16_t fault_p = 0;
    uint32_t fault_address = 0;
    const uint16_t fault = cpu_get_memory_fault_stop(&fault_p, &fault_address);
    const uint16_t fault_pgs = cpu_get_memory_fault_pgs(); /* 0 once the stop below is cleared */
    if (fault == (1u << 3u))
    {
        res->fault_pgs = fault_pgs; /* a page fault: the host's report of it (Nd100RunResult.fault_pgs) */
    }
    cpu_set_privileged_stop(false);
#ifdef ND100X_WITH_NDMON
    if (fault == (1u << 3u) && end != ND100_RUN_ABORTED && run_mon.glue != NULL)
    {
        /* A page fault on a page in no active segment of the program (ndmonlib mon_nd100_page_fault:
         * after MON 205B function 0). SINTRAN III VSX/500 L printed CR LF, "  ERROR 14 AT <P>;
         * OUTSIDE SEGMENT BOUNDS", CR LF, "PAGE NO.:     100", CR LF, CR LF and the @ (lane 2,
         * nd-lang docs/measurements/error-device-report-faults-lane2-2026-12-11.md section 3, probe
         * ERDB; round28-lane2-2026-12-13.md section 1, DEBUGGER). The text carries the lines up to
         * PAGE NO.; the host gives the line ends after it, as for ERROR 24. */
        RunPageFault pf;
        memset(&pf, 0, sizeof pf);
        pf.glue = run_mon.glue;
        pf.pgs = fault_pgs;
        pf.at = fault_p;
        if (run_mon_enter(req, run_page_fault_call, &pf) == 0)
        {
            if (pf.result == 1)
            {
                snprintf(res->text, sizeof res->text, "%s", pf.text);
                return run_finish(req, res, ND100_RUN_FAULT, fault_p, handler_before, context_before);
            }
            if (pf.result < 0)
            {
                snprintf(fault_why, sizeof fault_why, "%s", pf.why);
            }
        }
    }
#endif
    if (fault != 0 && end != ND100_RUN_ABORTED)
    {
        /* What SINTRAN III prints is not measured: no program on lane 2 gave one of these. */
        char reason[sizeof fault_why + 80];
        snprintf(reason, sizeof reason, "%s at P=%06oB, address %06oB%s%s",
                 fault == (1u << 3u)   ? "page fault"
                 : fault == (1u << 2u) ? "protect violation"
                                       : "memory out of range",
                 (unsigned)fault_p, (unsigned)fault_address, fault_why[0] ? ": " : "", fault_why);
        nd100_run_stop_text(res->text, sizeof res->text, reason);
        return run_finish(req, res, ND100_RUN_FAULT, fault_p, handler_before, context_before);
    }
    if (priv && end != ND100_RUN_ABORTED)
    {
        /* The line SINTRAN III prints on the user's terminal, with the address after the
         * instruction. Measured on lane 2 (SINTRAN III VSX/500 L on nd100x, 2026-12-09):
         * @LOAD-BINARY 100-ERRCOR-2339B, whose IOX 303 (164303B) at 004555B is the first
         * privileged instruction it runs, printed "  ERROR 24 AT   4556; PRIVILEGED INSTRUCTION"
         * and the @ came back; the error device got "ERROR * 15B:44B ... BAK01.4556B".
         * The instruction word itself stays in the dump (the program's memory). */
        (void)priv_instr;
#ifdef ND100X_WITH_NDMON
        run_error24(req, MON_ND100_ERROR24_PRIVILEGED, (uint16_t)(priv_p + 1u), res->text, sizeof res->text);
#else
        /* no ndmonlib, no SINTRAN: the host's own stop report */
        nd100_run_stop_text(res->text, sizeof res->text, "privileged instruction");
#endif
        return run_finish(req, res, ND100_RUN_FAULT, priv_p, handler_before, context_before);
    }

    if (illegal && end != ND100_RUN_ABORTED)
    {
        /* The line SINTRAN III prints, with the address after the instruction (lane 2,
         * 2026-12-02, 140177B, 141100B and 142501B: the program is ended and the @ is back). */
#ifdef ND100X_WITH_NDMON
        run_error24(req, MON_ND100_ERROR24_ILLEGAL, illegal_p, res->text, sizeof res->text);
#else
        /* no ndmonlib, no SINTRAN: the host's own stop report */
        nd100_run_stop_text(res->text, sizeof res->text, "illegal instruction");
#endif
        return run_finish(req, res, ND100_RUN_FAULT, (uint16_t)(illegal_p - 1u), handler_before,
                          context_before);
    }

    /* How it ended is read from the glue the calls went to: the host's with a host handler.
     * MON 0B LEAVE writes a stop notice too ("Program exit"), so the notice alone does not
     * tell a stop from the program's own end; program_ended does. */
    const Nd100MonGlue *end_glue = req->mon_handler ? req->mon_glue : &glue;
#ifdef WITH_DEBUGGER
    /* A watchpoint (--watch) stopped the CPU: say so, as for a monitor call stop. Without this
     * the shell printed nothing and the run looked like the program's own end. */
    if (end != ND100_RUN_ABORTED && cpu_get_stop_reason() == STOP_REASON_DATA_BREAKPOINT &&
        !(end_glue && end_glue->program_ended))
    {
        uint32_t waddr = 0;
        bool wwrite = false;
        uint16_t wpc = 0;
        cpu_get_last_watch_hit(&waddr, &wwrite, &wpc);
        snprintf(res->text, sizeof res->text, "watchpoint: %s of %06oB at P=%06oB\n",
                 wwrite ? "write" : "read", (unsigned)waddr, (unsigned)wpc);
        return run_finish(req, res, ND100_RUN_WATCHPOINT, wpc, handler_before, context_before);
    }
#endif
    if (end_glue)
    {
        if (end != ND100_RUN_ABORTED && end_glue->stop_text[0] && !end_glue->program_ended)
        {
            end = end_glue->fault        ? ND100_RUN_FAULT
                  : end_glue->user_break ? ND100_RUN_USER_BREAK
                  : (end_glue->input_ended ? ND100_RUN_INPUT_ENDED : ND100_RUN_MON_STOP);
        }
        snprintf(res->text, sizeof res->text, "%s", end_glue->stop_text);
    }
    else if (end != ND100_RUN_ABORTED)
    {
        end = ND100_RUN_MON_STOP;
        snprintf(res->text, sizeof res->text,
                 "nd100_run: the CPU stopped, and the host handler's glue was not given "
                 "(Nd100RunRequest.mon_glue): whether it was the program's own end is not known\n");
    }
    /* P stands after the MON that stopped the program; elsewhere it is the next instruction. */
    /* P stands after the MON of a user break too: SINTRAN III prints the MON's own address. */
    const uint16_t at = (end == ND100_RUN_MON_STOP || end == ND100_RUN_FAULT || end == ND100_RUN_USER_BREAK)
                            ? (uint16_t)(gPC - 1u)
                            : gPC;
    return run_finish(req, res, end, at, handler_before, context_before);
}

Nd100RunEnd nd100_run_execute(const Nd100RunRequest *req, Nd100RunResult *res)
{
    Nd100Cpu *const before = cpu_bound();
    if (req->cpu)
    {
        (void)cpu_bind(req->cpu);
    }
    if (!cpu_bound())
    {
        memset(res, 0, sizeof *res);
        res->end = ND100_RUN_LOAD_FAILED;
        snprintf(res->text, sizeof res->text,
                 "nd100_run: no ND-100 CPU to run on (Nd100RunRequest.cpu, or cpu_bind)\n");
        return res->end;
    }
    const Nd100RunEnd end = run_bound(req, res);
    (void)cpu_bind(before);
    return end;
}

Nd100RunEnd nd100_run_program(const Nd100RunRequest *req, const char *path, Nd100RunResult *res,
                              char *why, size_t whyn)
{
    memset(res, 0, sizeof *res);
    Nd100Loaded loaded;
    Nd100Cpu *const before = cpu_bound();
    if (req->cpu)
    {
        (void)cpu_bind(req->cpu);
    }
    const Nd100LoadResult lr = nd100_run_load(path, false, &loaded, why, whyn);
    (void)cpu_bind(before);
    if (lr == ND100_LOAD_FAILED)
    {
        res->end = ND100_RUN_LOAD_FAILED;
        return res->end;
    }
    if (lr == ND100_LOAD_HELD)
    {
        snprintf(why, whyn, "'%s' is not an autostart image (action %o): loaded, not run", path,
                 (unsigned)loaded.action);
        res->end = ND100_RUN_LOAD_FAILED;
        return res->end;
    }
    return nd100_run_execute(req, res);
}
