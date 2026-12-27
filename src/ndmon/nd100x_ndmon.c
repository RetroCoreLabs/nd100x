/*
 * nd100x_ndmon.c - monitor calls through ndmonlib, in shell mode only (nd100x_ndmon.h).
 *
 * The library nd100_mon (src/ndmon) since 2026-12-01; it was a file of the nd100x front end.
 * The handler takes a context (Nd100MonGlue: the session, and where the stop notices go), so
 * sintranx can give it with its own state (docs/RUN-PROGRAM-LIBRARY.md).
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * The MON instruction (opcode_mon_monitor_call, src/cpu/cpu_instr.c) calls the handler set with
 * cpu_set_mon_handler_ctx(). It is set here and only here, and only when nd100x runs in shell mode;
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

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cpu_types.h"

#ifdef ND100X_WITH_NDMON
#include <ndmon/mon.h>
#include <ndmon/mon_calling.h>
#include <ndmon/mon_command.h>
#include <ndmon/mon_command_line.h>
#include <ndmon/mon_dump.h>
#include <ndmon/mon_config.h>
#include <ndmon/mon_file_table.h>
#include <ndmon/mon_xat.h>
#include <ndmon/mon_terminal_state.h>
#include <ndmon/mon_terminal_types.h>
#include <ndmon/mon_parity.h>
#include <ndmon/mon_password.h>
#include <ndmon/mon_session.h>
#include <ndmon/mon_call_log.h>
#include <ndmon/mon_mode.h>
#endif

/* ---- What the shell keeps for one CPU (Nd100Cpu.shell_state, cpu_types.h) ------------------------
 * Made here the first time it is needed, emptied here when the CPU is reset, freed here when the CPU
 * is freed: the CPU only calls the two functions of its start (nd-lang
 * docs/ndmon-to-ndmonlib-2026-12-19.md step E). These fields were in the CPU record before. */
typedef struct NdmonCpuState
{
    CpuShellState base;         /* first: the CPU sees only this */
    uint64_t mon_cpu_reported;  /* instr_counter as far as given to ndmonlib as CPU time (mon_cpu_executed) */
    bool     program_started;   /* the call being handled made the shell's starter take a program */
    /* Reentrant segments put in physical memory by MON 323B in shell mode (ndmon_segment_in_memory):
     * one copy a segment on this machine, as SINTRAN III keeps one set of pages for every program
     * using it. Emptied at each program load (nd100x_ndmon_reentrant_forget; the memory is cleared). */
    uint16_t reentrant_segment[8];
    uint32_t reentrant_first_page[8];
    uint32_t reentrant_count;
    uint32_t reentrant_next_page;
    /* The program's swap copy (323B with SegmentNo 0 and RSEGM 0: SINTRAN's SPLRE writes the
     * background segment back, WSEGX): the 128 page-table entries of tables 1 and 2 and the
     * words of their pages. NULL until the first copy. */
    uint16_t *swap_words;
    uint32_t  swap_pte[128];
    bool      swap_valid;
    /* The entries of tables 1 and 2 that 323B put a reentrant segment's page in place of
     * (ndmon_pit_write): the program's own page there, where a write into the segment's page gets
     * its copy (ndmon_page_own_copy). Emptied with the reentrant segments. */
    uint32_t  overlay_pte[128];
    bool      overlay_saved[128];
} NdmonCpuState;

/* A CPU reset sets its instruction count to 0: the CPU time given to ndmonlib starts there too. */
static void ndmon_cpu_state_reset(CpuShellState *self)
{
    ((NdmonCpuState *)self)->mon_cpu_reported = 0;
}

static void ndmon_cpu_state_free(CpuShellState *self)
{
    NdmonCpuState *const st = (NdmonCpuState *)self;
    free(st->swap_words);
    free(st);
}

/* The shell's record of the CPU bound now; made on the first use. */
static NdmonCpuState *ndmon_cpu_state(void)
{
    Nd100Cpu *const cpu = ND100_CPU;
    if (cpu->shell_state == NULL)
    {
        NdmonCpuState *const st = calloc(1, sizeof *st);
        if (st == NULL)
        {
            fprintf(stderr, "nd100x: no memory for the shell's record of the CPU\n");
            abort();
        }
        st->base.on_reset = ndmon_cpu_state_reset;
        st->base.free_state = ndmon_cpu_state_free;
        cpu->shell_state = &st->base;
    }
    return (NdmonCpuState *)cpu->shell_state;
}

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
/* The stop notice: on stderr, or into glue->stop_text when the glue collects it (the run call,
 * src/ndmon/nd100_run.c, gives it back to its caller). */
static void ndmon_say(Nd100MonGlue *glue, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
static void ndmon_say(Nd100MonGlue *glue, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    if (glue && glue->collect_stop)
    {
        size_t n = strlen(glue->stop_text);
        if (n < sizeof glue->stop_text - 1)
        {
            vsnprintf(glue->stop_text + n, sizeof glue->stop_text - n, fmt, ap);
        }
    }
    else
    {
        vfprintf(stderr, fmt, ap);
    }
    va_end(ap);
}

static void stop_line(void *arg, const char *s)
{
    ndmon_say((Nd100MonGlue *)arg, "%s\n", s);
}

static void ndmon_stop(Nd100MonGlue *glue, uint16_t mon_number, const char *why, bool names_call)
{
    char reason[1024];
    if (names_call)
    {
        (void)snprintf(reason, sizeof reason, "%s", why ? why : "stopped");
    }
    else
    {
        (void)snprintf(reason, sizeof reason, "MON %oB: %s", (unsigned)mon_number, why ? why : "stopped");
    }
    ndmon_say(glue, "\n");
    nd100x_stop_wrap(reason, stop_line, glue);
    /* The registers as the program had them at the MON (the call's parameters on the ND-100),
     * and P of the MON: what a call that is not carried out yet was asked to do. */
    ndmon_say(glue, "[STOP] at P=%06o: A=%06o D=%06o T=%06o X=%06o B=%06o L=%06o\n",
              (unsigned)(uint16_t)(gPC - 1u), (unsigned)gA, (unsigned)gD, (unsigned)gT, (unsigned)gX,
              (unsigned)gB, (unsigned)gL);
    if (!(glue && glue->collect_stop))
    {
        fflush(stderr);
    }
    cpu_set_run_mode(CPU_SHUTDOWN);
}

void nd100_mon_glue_input_ended(Nd100MonGlue *glue)
{
    char why[96];
    snprintf(why, sizeof why, "the program waits for input on device %oB and the input has ended",
             (unsigned)glue->wait_device);
    glue->input_ended = 1;
    gPC = (uint16_t)(gPC + 1u); /* ndmon_stop takes P after the MON; the wait set it back */
    ndmon_stop(glue, glue->wait_mon, why, false);
}

void nd100_mon_glue_stop_named(Nd100MonGlue *glue, const char *why)
{
    /* ndmon_stop shows P one back (the MON); with no MON this shows P itself */
    gPC = (uint16_t)(gPC + 1u);
    ndmon_stop(glue, 0, why, true);
}

#ifdef ND100X_WITH_NDMON

/* The first access of a call that faulted (Nd100Cpu.mon_call_fault); the CPU argument of ndmonlib. */
typedef struct NdmonFault
{
    uint16_t address;
    bool write;
    MonSession *session; /* the session the call serves (NULL: the console), for a write's own page copy */
} NdmonFault;

static void ndmon_note_fault(NdmonFault *f, uint16_t fault_before, uint16_t address, bool write)
{
    if (f != NULL && fault_before == 0 && ND100_CPU->mon_call_fault != 0)
    {
        f->address = address;
        f->write = write;
    }
}

static uint16_t ndmon_read_word(void *cpu, uint16_t word_addr)
{
    const uint16_t before = ND100_CPU->mon_call_fault;
    const uint16_t word = cpu_memory_read(word_addr, true);
    ndmon_note_fault((NdmonFault *)cpu, before, word_addr, false);
    return word;
}

/* A word of a monitor call's parameter list (MonNd100.read_list_word, ndmonlib mon_calling.h): read as
 * SINTRAN III's GET6 reads it, with status bit 0 (PTM) set, so a non-P-relative read goes through the
 * level's alternative page table (ND-100 Functional Description ND-06.015.02 section 3.3.2). L07 resident
 * 000645B-000673B: LDA I ,B n between BSET ONE SSPTM and BSET ZRO SSPTM (NDInsight
 * tools/sintran-segment-carver/versions/L-VSX-500/resident/SINTRAN-DATA_commoncode.dis). Lane 2: after
 * MON 33B a 1-bank program's list is taken from page table 2 (nd-lang probes ESPLG, ESPLH, ESPLI,
 * docs/measurements/core-round30-2026-12-14.md section 1). The program's own PTM is put back after it. */
static uint16_t ndmon_read_list_word(void *cpu, uint16_t word_addr)
{
    uint16_t *const sts = &g_reg->reg[gPIL][_STS];
    const uint16_t ptm_before = (uint16_t)(*sts & (1u << STS_PAGE_TABLE_MODE));
    *sts = (uint16_t)(*sts | (1u << STS_PAGE_TABLE_MODE));
    const uint16_t word = ndmon_read_word(cpu, word_addr);
    *sts = (uint16_t)((*sts & ~(1u << STS_PAGE_TABLE_MODE)) | ptm_before);
    return word;
}

static uint32_t ndmon_pit_read(void *cpu, unsigned pit, unsigned page);
static int ndmon_page_own_copy(void *cpu, unsigned pit, unsigned page, uint16_t protect, char *why, size_t why_max);

/* A word a monitor call writes into the program's memory. A write into a page of the program's reentrant
 * segment (a protect violation, its PIT entry entered without write permit) goes to SINTRAN III's level 14
 * routine as a program's own store does (ndmonlib mon_nd100_protect_violation, IIC02): the program gets its own
 * copy of the page and the word is written there. Lane 2 (nd-lang probes MONSO10 then MONSO4,
 * docs/measurements/reentrant-segments-write-2026-12-09.md section 3): MON 113B with its array in a page DS1D
 * was put over returned, its word read back, the page's other words were DS1D's, and the next program that put
 * DS1D over the page read DS1D's own word. Any other fault stays the call's fault, as before. */
static void ndmon_write_word(void *cpu, uint16_t word_addr, uint16_t val)
{
    const uint16_t before = ND100_CPU->mon_call_fault;
    cpu_memory_write(val, word_addr, true, WRITEMODE_WORD);
    if (before == 0 && (ND100_CPU->mon_call_fault & (1u << 2u)) != 0 && cpu != NULL)
    {
        MonContext ctx;
        memset(&ctx, 0, sizeof ctx);
        ctx.session = ((NdmonFault *)cpu)->session;
        ctx.nd100_pit_read = ndmon_pit_read;
        ctx.nd100_page_own_copy = ndmon_page_own_copy;
        /* PGS read as SINTRAN III's level 14 routine reads it (*TRA PGS in IIC02), which unlocks it: a locked PGS
         * keeps the first fault's page, so the call's next fault in another page would be taken for that one
         * (UE-FUNC-C's 144B across pages 36B and 37B; ND-06.015.02, the PGS lock). */
        const uint16_t pgs = gPGS;
        gPGS_Lock = false;
        gPGS = 0;
        char why[200];
        if (mon_nd100_protect_violation(&ctx, pgs, why, sizeof why) == 1)
        {
            ND100_CPU->mon_call_fault = 0;
            cpu_memory_write(val, word_addr, true, WRITEMODE_WORD);
        }
    }
    ndmon_note_fault((NdmonFault *)cpu, before, word_addr, true);
}

/* An output word of a monitor call (MonNd100.write_list_word, ndmonlib mon_calling.h): written as SINTRAN III
 * writes a call's outputs, through the level's alternative page table, the write twin of ndmon_read_list_word:
 * status bit 0 (PTM) set around the same write ndmon_write_word makes (its protect-violation handling included),
 * then the program's own PTM put back. Lane 2 after MON 33B (2026-12-22): 57B's five words and 262B's buffer
 * (nd-lang probe M2SGU), 25B's block (M2IC), 7B's area and 256B's text (M2WB) were written behind page table 2
 * only, the program's own page left as it was (ndmonlib docs/BUGS.md M183; the owner's answer to question 40). */
static void ndmon_write_list_word(void *cpu, uint16_t word_addr, uint16_t val)
{
    uint16_t *const sts = &g_reg->reg[gPIL][_STS];
    const uint16_t ptm_before = (uint16_t)(*sts & (1u << STS_PAGE_TABLE_MODE));
    *sts = (uint16_t)(*sts | (1u << STS_PAGE_TABLE_MODE));
    ndmon_write_word(cpu, word_addr, val);
    *sts = (uint16_t)((*sts & ~(1u << STS_PAGE_TABLE_MODE)) | ptm_before);
}

/* MON 323B SegmentOverlay (ndmonlib mon_323B_SegmentOverlay.c has the SINTRAN sources): the
 * reentrant segment's pages are put in physical memory once on this machine and the program's
 * page-table entries point at them; nothing is copied into the program's own pages.
 * Physical pages from 200B on (word 0x20000): pages 0-177B hold Bank 1 and Bank 2
 * (ND100_RUN_BANK2_PHYS_BASE). Where SINTRAN puts them is its core map's choice and is not
 * visible to the program. Written as disc transfers write memory (mms_dma_write_physical_memory),
 * as the :PROG loader does. */
#define NDMON_REENTRANT_FIRST_PAGE 0200u

static int ndmon_segment_in_memory(void *cpu, unsigned segment, const uint16_t *words, unsigned pages,
                                   uint32_t *first_page, char *why, size_t why_max)
{
    (void)cpu;
    NdmonCpuState *const st = ndmon_cpu_state();
    for (uint32_t i = 0; i < st->reentrant_count; i++)
    {
        if (st->reentrant_segment[i] == segment)
        {
            *first_page = st->reentrant_first_page[i];
            return 0;
        }
    }
    const uint32_t first = st->reentrant_count == 0 ? NDMON_REENTRANT_FIRST_PAGE : st->reentrant_next_page;
    if (st->reentrant_count >= sizeof st->reentrant_segment / sizeof st->reentrant_segment[0])
    {
        snprintf(why, why_max, "nd100x keeps at most 8 reentrant segments a machine");
        return -1;
    }
    if (mms_memory_bank_lookup((first + pages) * 1024u - 1u) == NULL)
    {
        snprintf(why, why_max, "no memory for %u pages from physical page %o", pages, (unsigned)first);
        return -1;
    }
    for (uint32_t i = 0; i < pages * 1024u; i++)
    {
        mms_dma_write_physical_memory((int)(first * 1024u + i), words[i]);
    }
    st->reentrant_segment[st->reentrant_count] = (uint16_t)segment;
    st->reentrant_first_page[st->reentrant_count] = first;
    st->reentrant_count++;
    st->reentrant_next_page = first + pages;
    *first_page = first;
    return 0;
}

/* A page-table entry, as machine_prog_map_two_bank writes them (4-table layout, tables 1 and 2):
 * the protect word in the upper half (WPM RPM FPM WIP PGU ring), the physical page below. */
static void ndmon_pit_write(void *cpu, unsigned pit, unsigned page, uint16_t protect, uint32_t phys_page)
{
    (void)cpu;
    NdmonCpuState *const st = ndmon_cpu_state();
    if (pit >= 1u && pit <= 2u && page <= 63u)
    {
        /* The program's own page this entry had (SPLRE takes it off the background segment);
         * a write into the segment's page gets its copy there (ndmon_page_own_copy). */
        const uint32_t i = (pit - 1u) * 64u + page;
        if (!st->overlay_saved[i])
        {
            st->overlay_pte[i] = mms_get_page_table_entry(pit, page, Four);
            st->overlay_saved[i] = true;
        }
    }
    (void)mms_update_page_table_entry(pit, page, Four, ((uint32_t)protect << 16) | phys_page);
}

/* Page table pit, entry page, as it is now (ndmonlib nd100_pit_read). */
static uint32_t ndmon_pit_read(void *cpu, unsigned pit, unsigned page)
{
    (void)cpu;
    return mms_get_page_table_entry(pit, page, Four);
}

/* A write into a reentrant segment's page (ndmonlib nd100_page_own_copy, SINTRAN's WREENT as lane 2
 * shows it, nd-lang probes MONSO3 and MONSO4): the words of the page the entry points at now go to
 * the program's own page that ndmon_pit_write saw there before, and the entry points at that page
 * with `protect`. The segment's pages are not changed: other programs keep reading them. Written as
 * disc transfers write memory (mms_dma_write_physical_memory), as ndmon_segment_in_memory does. */
static int ndmon_page_own_copy(void *cpu, unsigned pit, unsigned page, uint16_t protect, char *why,
                               size_t why_max)
{
    (void)cpu;
    NdmonCpuState *const st = ndmon_cpu_state();
    if (pit < 1u || pit > 2u || page > 63u || !st->overlay_saved[(pit - 1u) * 64u + page])
    {
        snprintf(why, why_max, "page table %u entry %o was not entered by 323B", pit, page);
        return -1;
    }
    const uint32_t i = (pit - 1u) * 64u + page;
    const uint32_t from = (mms_get_page_table_entry(pit, page, Four) & 0x3FFFu) * 1024u;
    const uint32_t own = st->overlay_pte[i] & 0x3FFFu;
    for (uint32_t w = 0; w < 1024u; w++)
    {
        mms_dma_write_physical_memory((int)(own * 1024u + w),
                                      (uint16_t)mms_dma_read_physical_memory((int)(from + w)));
    }
    (void)mms_update_page_table_entry(pit, page, Four, ((uint32_t)protect << 16) | own);
    return 0;
}

/* The program's swap copy: its page-table entries of tables 1 and 2 and the words of those pages,
 * as they are now (ndmonlib nd100_swap_write; SINTRAN SPLRE WSEGX 071134B). */
static int ndmon_swap_write(void *cpu, char *why, size_t why_max)
{
    (void)cpu;
    NdmonCpuState *const st = ndmon_cpu_state();
    if (st->swap_words == NULL)
    {
        st->swap_words = malloc(128u * 1024u * sizeof *st->swap_words);
        if (st->swap_words == NULL)
        {
            snprintf(why, why_max, "no memory for the swap copy");
            return -1;
        }
    }
    for (uint32_t i = 0; i < 128u; i++)
    {
        const uint32_t pte = mms_get_page_table_entry(1u + i / 64u, i % 64u, Four);
        const uint32_t phys = (pte & 0x3FFFu) * 1024u;
        st->swap_pte[i] = pte;
        for (uint32_t w = 0; w < 1024u; w++)
        {
            /* the memory word, as SINTRAN's swap copy (disc DMA) reads it: at 177400B-177777B the CPU sees
             * the page-table shadow memory instead (WP-MAIN-N09 lost its link block there, nd-lang core round 39) */
            st->swap_words[i * 1024u + w] = (uint16_t)mms_dma_read_physical_memory((int)(phys + w));
        }
    }
    st->swap_valid = true;
    return 0;
}

/* Page table pit (1 or 2), entry page: back to the program's own page as the swap copy has it,
 * with the swap copy's words (ndmonlib nd100_page_back; lane 2, nd-lang probe MONSO2). */
static int ndmon_page_back(void *cpu, unsigned pit, unsigned page, char *why, size_t why_max)
{
    (void)cpu;
    NdmonCpuState *const st = ndmon_cpu_state();
    if (!st->swap_valid || pit < 1u || pit > 2u || page > 63u)
    {
        snprintf(why, why_max, "no swap copy of page table %u entry %o", pit, page);
        return -1;
    }
    const uint32_t i = (pit - 1u) * 64u + page;
    const uint32_t phys = (st->swap_pte[i] & 0x3FFFu) * 1024u;
    for (uint32_t w = 0; w < 1024u; w++)
    {
        mms_dma_write_physical_memory((int)(phys + w), st->swap_words[i * 1024u + w]);
    }
    (void)mms_update_page_table_entry(pit, page, Four, st->swap_pte[i]);
    st->overlay_saved[i] = false;
    return 0;
}

/* Page table pit (1 or 2), entry page: back to the program's own page, the one ndmon_pit_write saw there before
 * 323B or the subsystem start entered a segment's page, with the words of a swap area this run never wrote
 * (ndmonlib nd100_page_unwritten; lane 2, nd-lang probes MONSV, MONSW and MONSX: such a page is usable and reads
 * words no one in the run wrote). The words written here are 0, which is right only on a fresh pack: on lane 2 such a
 * page reads the terminal's background segment on the disc, the swap copy the last program left there, whichever
 * program it was (nd-lang probes MONFW then MONSW, new-planc docs/measurements/reentrant-unwritten-page-2026-12-22.md:
 * 000000B on a fresh pack, PMONFW's 062002B and 062004B after PMONFW). This machine keeps no such swap copy per
 * terminal, so after a program that left one these words are wrong (BUGS.md, "Unwritten page after 323B is always
 * 0"). The protect word is the own page's. */
static int ndmon_page_unwritten(void *cpu, unsigned pit, unsigned page, char *why, size_t why_max)
{
    (void)cpu;
    NdmonCpuState *const st = ndmon_cpu_state();
    if (pit < 1u || pit > 2u || page > 63u)
    {
        snprintf(why, why_max, "page table %u entry %o is not the program's", pit, page);
        return -1;
    }
    const uint32_t i = (pit - 1u) * 64u + page;
    const uint32_t own = st->overlay_saved[i] ? st->overlay_pte[i] : mms_get_page_table_entry(pit, page, Four);
    if (((own >> 16) & 0160000u) == 0u)
    {
        snprintf(why, why_max, "page table %u entry %o has no page of the program's own", pit, page);
        return -1;
    }
    const uint32_t phys = (own & 0x3FFFu) * 1024u;
    for (uint32_t w = 0; w < 1024u; w++)
    {
        mms_dma_write_physical_memory((int)(phys + w), 0u);
    }
    (void)mms_update_page_table_entry(pit, page, Four, own);
    st->overlay_saved[i] = false;
    return 0;
}

/* The console ndmonlib writes the program's terminal bytes to, and reads them from once
 * nd100x_ndmon_set_input has given the input side (1B InByte). */
static ConsoleIO s_console;
static Nd100xNdmonStartProgram s_starter; /* the shell's */
static Nd100xNdmonInputEnded s_input_ended;
static bool s_commands_on; /* the shell's lines go through ndmonlib's command list */

/* MON 33B AltPageTable and 34B NormalPageTable as an ndmonlib host call (mon_calling.h): only the
 * PCR of the current level changes; P+1, the registers as they were (mms_alt_page_table). */
static MonResult ndmon_alt_page_table(MonContext *ctx, MonNd100 *cpu)
{
    (void)cpu;
    MonRtProgram *const rt = mon_session()->rt_program;
    if (ctx->mon_number == 033u && rt != NULL)
    {
        /* An RT program: the manual (ND-860228.2 page 76) "RT programs may use any page table". Lane 2, probe
         * PTA (nd-lang docs/measurements/test-content-lane2-2026-12-17.md section 11): the alternative table
         * becomes the one in the parameter, whose list is read through the alternative table as it was
         * (ndmon_read_list_word); status bit 0 is not changed; LIST-RT-DESCRIPTION then shows it as ACTUAL
         * APIT. Page tables 1 and 2 were measured; others stop by name. */
        const uint16_t table = ndmon_read_list_word(NULL, ndmon_read_list_word(NULL, (uint16_t)gA));
        if (table != 1u && table != 2u)
        {
            ctx->halt_requested = 1;
            ctx->halt_reason = "MON 33B from an RT program with a page table other than 1 or 2 (not measured)";
            return MON_SUCCESS;
        }
        const uint16_t pcr = g_reg->reg_PCR[CURR_LEVEL];
        g_reg->reg_PCR[CURR_LEVEL] = (uint16_t)((pcr & ~(0x3u << 7)) | ((unsigned)table << 7));
        rt->actual.apit = table;
        mon_program_page_table_switched(true);
        return MON_SUCCESS;
    }
    mms_alt_page_table(ctx->mon_number == 033u);
    /* ndmonlib is told, for the program of the session being served (mon_program_page_table_switched, ndmonlib
     * mon_session.h; the owner's answer to question 38): calls SINTRAN III refuses after 33B stop by name there
     * (120B: lane 2 gave 174B, nd-lang probe M2SGY, ndmonlib BUGS M183). */
    mon_program_page_table_switched(ctx->mon_number == 033u);
    return MON_SUCCESS;
}

/* The call, for the CPU this thread works with. */
static void glue_call(Nd100MonGlue *glue, uint16_t mon_number)
{
    if (glue)
    {
        glue->wait = NULL;
    }
    /* CPU time (ndmonlib mon_cpu_executed): the instructions this CPU executed since the last
     * monitor call, the MON itself included (instr_counter goes up before an instruction is
     * carried out), for the program of the session the call is made for. The rate is the CPU's
     * speed setting (cpu_throttle_get_mhz: 0.5275 MHz, or -Z), the one the clock's 10550
     * instructions a 20 ms tick rest on: one source, read at every call so -Z is followed. */
    {
        Nd100Cpu *const cpu = ND100_CPU;
        MonSession *const before = (glue && glue->session) ? mon_session_serve(glue->session) : NULL;
        mon_cpu_rate_set(MON_CPU_ND100, (uint64_t)(cpu_throttle_get_mhz() * 1000000.0 + 0.5));
        mon_cpu_executed(MON_CPU_ND100, cpu->instr_counter - ndmon_cpu_state()->mon_cpu_reported);
        ndmon_cpu_state()->mon_cpu_reported = cpu->instr_counter;
        if (glue && glue->session)
        {
            (void)mon_session_serve(before);
        }
    }
    /* MON 33B and 34B change the CPU's page-table registers, which only the machine holds
     * (mms_alt_page_table, src/cpu/cpu_mms.c, with the manual text). They still go through
     * ndmonlib's dispatcher, as a host call, so that they are what every other call is there:
     * in the session's monitor-call log, the crash-dump ring and ND100X_MON_TRACE, with the typed
     * bytes moved in and the refused-call check made first. Before, nd100x answered them here and
     * ndmonlib never saw them: sintranx's log of a 34B/33B/27B/323B loop showed only 27B and 323B
     * (nd-lang docs/measurements/lane-c-round13-2026-12-14.md, item 2). Set at every call, because
     * mon_init empties the host-call table and sintranx calls mon_init itself. */
    if (mon_number == 033u || mon_number == 034u)
    {
        if (mon_nd100_set_host_call(mon_number, ndmon_alt_page_table) != 0)
        {
            ndmon_stop(glue, mon_number, "ndmonlib has a calling form of its own for this call; nd100x's is not used", false);
            return;
        }
    }

    MonContext ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.mon_number = mon_number;
    ctx.instruction_address = (uint16_t)(gPC - 1u);
    ctx.return_address = gPC;
    ctx.session = glue ? glue->session : NULL; /* NULL: the console session */
    /* This host sets B from escape_b at an ESC restart (below), so ndmonlib may give the ESC restart after
     * 60B 15B instead of stopping by name (ndmonlib MonContext.escape_b_host, BUGS.md M190). */
    ctx.escape_b_host = 1;
    ctx.nd100_segment_in_memory = ndmon_segment_in_memory;
    ctx.nd100_pit_write = ndmon_pit_write;
    ctx.nd100_swap_write = ndmon_swap_write;
    ctx.nd100_page_back = ndmon_page_back;
    ctx.nd100_page_unwritten = ndmon_page_unwritten;
    ctx.nd100_pit_read = ndmon_pit_read;
    ctx.nd100_page_own_copy = ndmon_page_own_copy;

    MonNd100 c;
    memset(&c, 0, sizeof c);
    c.a = gA;
    c.d = gD;
    c.t = gT;
    c.x = gX;
    c.l = gL;
    c.b = gB;
    NdmonFault fault = {0, false, ctx.session};
    c.cpu = &fault;
    c.read_word = ndmon_read_word;
    c.write_word = ndmon_write_word;
    c.read_list_word = ndmon_read_list_word;
    c.write_list_word = ndmon_write_list_word;

    mon_wait_enter(glue ? &glue->call_wait : NULL, &ctx);
    ND100_CPU->mon_call_fault = 0;
    ND100_CPU->in_mon_call = true;
    (void)mon_nd100_dispatch(&ctx, &c);
    ND100_CPU->in_mon_call = false;
    if (ND100_CPU->mon_call_fault != 0)
    {
        /* What the call did with the zero it read, or before the fault, is done; its answer and its
         * registers are not given to the program. */
        char why[96];
        snprintf(why, sizeof why, "the call %s address %06oB, which is not in the program's memory",
                 fault.write ? "wrote to" : "read", (unsigned)fault.address);
        if (glue)
        {
            glue->fault = 1;
        }
        ndmon_stop(glue, mon_number, why, false);
        return;
    }

    /* ND100X_MON_TRACE set: one line a call on stderr, the registers before and after and the
     * skip, so the calls a program makes before it stops can be read in order. */
    if (getenv("ND100X_MON_TRACE") != NULL)
    {
        fprintf(stderr, "[MON %oB] P=%06o in A=%06o D=%06o T=%06o X=%06o out A=%06o D=%06o T=%06o X=%06o%s%s\n",
                (unsigned)mon_number, (unsigned)ctx.instruction_address, (unsigned)gA, (unsigned)gD,
                (unsigned)gT, (unsigned)gX, (unsigned)c.a, (unsigned)c.d, (unsigned)c.t, (unsigned)c.x,
                c.skip == 1 ? " skip" : "", ctx.wait_requested ? " wait" : "");
        /* ND100X_MON_TRACE=2: also the 40B words from A, 10B from T and 20B from X (data space),
         * for calls that pass an address in a register (a text, a list) */
        if (getenv("ND100X_MON_TRACE")[0] == '2')
        {
            fprintf(stderr, "   @A:");
            for (uint16_t k = 0; k < 040u; k++)
            {
                fprintf(stderr, " %06o", (unsigned)ndmon_read_word(NULL, (uint16_t)(gA + k)));
            }
            fprintf(stderr, "\n   @T:");
            for (uint16_t k = 0; k < 010u; k++)
            {
                fprintf(stderr, " %06o", (unsigned)ndmon_read_word(NULL, (uint16_t)(gT + k)));
            }
            fprintf(stderr, "\n   @(A):");   /* A as a list of addresses: the word at each */
            for (uint16_t k = 0; k < 6u; k++)
            {
                fprintf(stderr, " %06o",
                        (unsigned)ndmon_read_word(NULL, ndmon_read_word(NULL, (uint16_t)(gA + k))));
            }
            fprintf(stderr, "\n   @X:");
            for (uint16_t k = 0; k < 020u; k++)
            {
                fprintf(stderr, " %06o", (unsigned)ndmon_read_word(NULL, (uint16_t)(gX + k)));
            }
            fprintf(stderr, "\n");
        }
    }

    if (ctx.escape_to_handler && !ctx.halt_requested)
    {
        /* ESCAPE went to the program's own escape handler (300B): the call is not committed and
         * gives no answer; the program goes on at the handler with A, T, X and L as SINTRAN III
         * gives them, D and B as they were unless ndmonlib sets them (escape_set_d, escape_set_b)
         * (ndmonlib MonContext.escape_to_handler, BUGS.md M84;
         * nd-lang docs/measurements/user-escape-nd100-2026-12-07.md, probes EUSLA and EUSLB). */
        gA = ctx.escape_a;
        gT = ctx.escape_t;
        gX = ctx.escape_x;
        gL = ctx.escape_l;
        if (ctx.escape_set_d)
        {
            /* ESCAPE while MONED read device 0: D as MONED's ETCI left it, 026125B (ndmonlib
             * MonContext.escape_set_d; nd-lang probe MPAC on lane 2) */
            gD = ctx.escape_d;
        }
        if (ctx.escape_set_b)
        {
            /* The ESC restart after 60B 15B: B of the program's last 60B call (ndmonlib
             * MonContext.escape_set_b, BUGS.md M190; lane B 2026-12-23, write watch on the record) */
            gB = ctx.escape_b;
        }
        gPC = ctx.escape_p;
        return;
    }
    if (ctx.halt_requested && ctx.program_ended && ndmon_cpu_state()->program_started)
    {
        /* The program started another one (70B with a program name) and ends here, as under
         * SINTRAN III; the shell loads the next one when the machine loop stops. */
        ndmon_cpu_state()->program_started = false;
        if (glue)
        {
            glue->program_ended = 1;
        }
        cpu_set_run_mode(CPU_SHUTDOWN);
        return;
    }
    if (ctx.halt_requested)
    {
        /* MON 0B LEAVE also halts with a notice ("Program exit"); program_ended says it was
         * the program's own end and not a stop by another call. */
        if (glue)
        {
            glue->program_ended = ctx.program_ended ? 1 : 0;
            glue->user_break = ctx.user_break ? 1 : 0;
        }
        ndmon_stop(glue, mon_number, ctx.halt_reason, ctx.halt_reason != NULL);
        return;
    }
    switch (mon_wait_note(glue ? &glue->call_wait : NULL, &ctx))
    {
    case 0: /* no wait of the call's own */
        break;
    case 1:
        /* The call waits for something of its own, not for typed input (ndmonlib mon_wait.h):
         * noted in the glue, for nd100_run_execute to make on the program's thread. The MON is
         * made again after it. */
        gPC = (uint16_t)ctx.instruction_address;
        return;
    default:
        ndmon_stop(glue, mon_number,
                   "the call waits for something of its own, and no run library makes the wait", false);
        return;
    }
    if (ctx.wait_requested)
    {
        /* Nothing typed yet (1B on the terminal): SINTRAN suspends the program at the call
         * ("the program waits if there is no bytes in the input buffer", manual 1B). Here the
         * call is not committed (ndmonlib wrote no register back) and P goes back to the MON,
         * so the CPU makes the call again; between the tries the machine loop goes on, and the
         * keyboard and telnet bytes reach the terminal card, where the next try finds them.
         * With no input side, or when no byte can come any more, the run stops by name.
         *
         * The console asked is the one of the session the call was made for (ctx.session, or
         * the console session when that is NULL), the one ndmonlib's 1B read from - not the
         * shell's own s_console. sintranx runs each program in a MonSession of its own whose
         * console is its terminal window; asking s_console there stopped every interactive
         * ND-100 program at its first 1B (sintranx BUGS S11). nd500x decides the same way,
         * through mon_console_wait_for_input on the served session (nd500_run.c). */
        MonSession *const served = ctx.session ? ctx.session : mon_session();
        ConsoleIO *const con = served ? served->console : NULL;
        if (con == NULL || con->read_char == NULL)
        {
            ndmon_stop(glue, mon_number, "the call waits for input; this shell has no terminal input", false);
            return;
        }
        char ended_why[96];
        snprintf(ended_why, sizeof ended_why,
                 "the program waits for input on device %oB and the input has ended",
                 (unsigned)ctx.wait_device);
        if (con == &s_console)
        {
            /* The nd100x shell's own terminal: its host tells when the input has ended. */
            if (s_input_ended && s_input_ended(s_console.context))
            {
                if (glue)
                {
                    glue->input_ended = 1;
                }
                ndmon_stop(glue, mon_number, ended_why, false);
                return;
            }
        }
        else
        {
            /* A session with a console of its own: that console tells. line_gone: the line
             * is gone for good. wait_for_input: the program's thread blocks until a byte comes
             * (nd100_run_execute, from what is noted in the glue), 0 when none can come any
             * more; not here, on the thread the host gives its monitor calls, where every other
             * program's calls would wait too (sintranx BUGS S6). nd500x does the same
             * (nd500_run.c, run_wait_input). Without it the MON is tried again after the host's
             * work between slices, as for the shell. */
            if (con->line_gone && con->line_gone(con->context))
            {
                if (glue)
                {
                    glue->input_ended = 1;
                }
                ndmon_stop(glue, mon_number, ended_why, false);
                return;
            }
            if (glue)
            {
                MonInputWait w;
                MonSession *const before = mon_session_serve(served);
                mon_console_wait_begin(&w);
                (void)mon_session_serve(before);
                if (!w.ready && w.wait)
                {
                    glue->wait = w.wait;
                    glue->wait_context = w.context;
                    glue->wait_mon = mon_number;
                    glue->wait_device = ctx.wait_device;
                }
            }
        }
        gPC = (uint16_t)ctx.instruction_address; /* the MON again */
        /* The next try of the MON is the same call, not an instruction of the program: SINTRAN
         * suspends a program that waits, and it uses no CPU time. Not counted. */
        ndmon_cpu_state()->mon_cpu_reported++;
        return;
    }
    if (ctx.break_requested)
    {
        ndmon_stop(glue, mon_number, "break requested by the call", false);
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

void nd100_mon_glue_call(void *context, uint16_t mon_number)
{
    Nd100MonGlue *const glue = (Nd100MonGlue *)context;
    Nd100Cpu *const before = cpu_bound();
    if (glue && glue->cpu)
    {
        (void)cpu_bind(glue->cpu);
    }
    glue_call(glue, mon_number);
    (void)cpu_bind(before);
}

int nd100_mon_glue_protect_violation(Nd100MonGlue *glue, uint16_t pgs, char *why, size_t why_max)
{
    Nd100Cpu *const before = cpu_bound();
    if (glue && glue->cpu)
    {
        (void)cpu_bind(glue->cpu);
    }
    MonContext ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.session = glue ? glue->session : NULL; /* NULL: the console session */
    ctx.nd100_pit_read = ndmon_pit_read;
    ctx.nd100_page_own_copy = ndmon_page_own_copy;
    const int r = mon_nd100_protect_violation(&ctx, pgs, why, why_max);
    (void)cpu_bind(before);
    return r;
}

int nd100_mon_glue_page_fault(Nd100MonGlue *glue, uint16_t pgs, uint16_t at, char *text, size_t text_max,
                              char *why, size_t why_max)
{
    Nd100Cpu *const before = cpu_bound();
    if (glue && glue->cpu)
    {
        (void)cpu_bind(glue->cpu);
    }
    MonContext ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.session = glue ? glue->session : NULL; /* NULL: the console session */
    const int r = mon_nd100_page_fault(&ctx, pgs, at, text, text_max, why, why_max);
    (void)cpu_bind(before);
    return r;
}

/* The pages of a reentrant subsystem (nd100x_ndmon.h): the same page-table hooks as 323B has, so the
 * segment is put in memory once (ndmon_segment_in_memory) and a write into one of its pages gets the
 * program its own copy (ndmon_pit_write keeps the program's own page for ndmon_page_own_copy). */
int nd100x_ndmon_reentrant_enter(unsigned segment, char *why, size_t why_max)
{
    MonContext ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.nd100_segment_in_memory = ndmon_segment_in_memory;
    ctx.nd100_pit_write = ndmon_pit_write;
    ctx.nd100_pit_read = ndmon_pit_read;
    ctx.nd100_page_own_copy = ndmon_page_own_copy;
    return mon_nd100_reentrant_enter(&ctx, segment, why, why_max);
}

int nd100x_ndmon_start_registers(uint16_t xtadlb[6])
{
    return mon_nd100_start_registers(xtadlb);
}

bool nd100x_ndmon_enable(Nd100xNdmonWriteChar write_char, void *ctx, const char *files_root,
                         const char *user)
{
    /* The console first, then ndmonlib's start (mon_host_start: the root and the user, the layout check,
     * mon_init, the file table, the terminal-type file, the console, the 70B summary at exit; nd-lang
     * docs/ndmon-to-ndmonlib-2026-12-19.md step C). nd100x and ndmonlib must agree on MonSystem, MonSession
     * and MonProgram (ndmonlib MON_LAYOUT_CHECK; sintranx BUGS S108): nd100x stops, naming the record. */
    if (write_char)
    {
        memset(&s_console, 0, sizeof s_console);
        s_console.context = ctx;
        s_console.write_char = write_char;
    }
    char layout_why[200];
    if (MON_HOST_START(files_root, user, write_char ? &s_console : NULL, layout_why, sizeof layout_why) != 0)
    {
        fprintf(stderr, "nd100x: %s\n", layout_why);
        exit(1);
    }
    s_input_ended = NULL;
    s_commands_on = true;
    if (cpu_bound())
    {
        cpu_set_mon_handler_ctx(nd100_mon_glue_call, NULL);
    }
    return true;
}

void nd100x_ndmon_set_input(Nd100xNdmonReadChar read_char, Nd100xNdmonCharAvailable char_available,
                            Nd100xNdmonInputEnded input_ended, Nd100xNdmonPeekInput peek_input)
{
    s_console.read_char = read_char;
    s_console.char_available = char_available;
    s_console.peek_waiting = peek_input;
    s_console.even_parity = true;
    s_console.converts_when_typed = true;   /* capitals are made in nd100x_ndmon_typed_byte, when typed */
    s_input_ended = input_ended;
}

/* The own terminal: device 1 (and 0), as 16B and 17B take it (ndmonlib mon_16B). */
#define ND100X_OWN_TERMINAL 1u

static int command_steps(const char *line, const char *const *own, size_t own_count, Nd100xNdmonAsk ask,
                         MonCommandStep *step);

/* SET-/GET-TERMINAL-TYPE: the whole line through ndmonlib's command layer (no own commands), the
 * same reading of the line as at the @ prompt. A form not measured stops by name. */
static void terminal_type_line(const char *line, Nd100xNdmonAsk ask)
{
    MonCommandStep step;
    const int r = command_steps(line, NULL, 0, ask, &step);
    if (r == MON_COMMAND_NOT_SUPPORTED)
    {
        printf("%s: not carried out (%s)\n", step.command ? step.command : "the command", step.why);
    }
}

void nd100x_ndmon_set_terminal_type(const char *line, Nd100xNdmonAsk ask)
{
    terminal_type_line(line, ask);
}

void nd100x_ndmon_get_terminal_type(const char *line, Nd100xNdmonAsk ask)
{
    terminal_type_line(line, ask);
}

void nd100x_ndmon_terminal_types(void)
{
    mon_vtm_print_list(stdout);
}

bool nd100x_ndmon_commands_on(void)
{
    return s_commands_on;
}

/* The console of a command carried out from the shell: its bytes go to the shell's own output as
 * they are (SINTRAN III's CR LF line ends). */
static void command_put(void *context, int ch)
{
    (void)context;
    (void)fputc(ch, stdout);
}

static ConsoleIO s_command_console = {.write_char = command_put};

/* The console before the first MODE job: given back when no job is left */
static ConsoleIO *s_job_prev;
static bool s_job_prev_set;

/* The shell's ask, called by ndmonlib's mon_command_line (its context is the ask itself). */
static char *command_ask(const char *prompt, bool secret, void *ctx)
{
    const Nd100xNdmonAsk ask = *(const Nd100xNdmonAsk *)ctx;
    return ask(prompt, secret);
}

/* The line through ndmonlib, its questions asked (mon_command_line: the MODE job's next line or the
 * shell's ask; nd-lang docs/ndmon-to-ndmonlib-2026-12-19.md step D); the last step's result. */
static int command_steps(const char *line, const char *const *own, size_t own_count, Nd100xNdmonAsk ask,
                         MonCommandStep *step)
{
    return mon_command_line(line, own, own_count, &s_command_console, command_ask, &ask, stdout, step);
}

/* A program by its name alone, or after RECOVER: the own user, then SYSTEM. */
static Nd100xCommandResult command_program(const char *line, Nd100xCommand *out)
{
    const char *args = "";
    char why[300] = "";
    ConsoleIO *const before = mon_file_table_get_console();
    mon_file_table_set_console(&s_command_console);
    const int r = mon_command_program(line, out->path, sizeof out->path, &args, why, sizeof why);
    mon_file_table_set_console(before);
    (void)fflush(stdout);
    if (r == MON_COMMAND_START_PROGRAM)
    {
        (void)snprintf(out->args, sizeof out->args, "%s", args);
        return ND100X_COMMAND_START;
    }
    if (r != MON_COMMAND_DONE)
    {
        printf("%s: not carried out (%s)\n", line, why);
    }
    return ND100X_COMMAND_REFUSED;
}

Nd100xCommandResult nd100x_ndmon_command(const char *line, const char *const *own, size_t own_count,
                                         Nd100xNdmonAsk ask, Nd100xCommand *out)
{
    char text[300];
    MonCommandStep step;
    memset(out, 0, sizeof *out);
    (void)snprintf(text, sizeof text, "%s", line);
    for (char *q = text; *q; q++)
    {
        if (*q == '\t') /* a tab separates as a space does */
        {
            *q = ' ';
        }
    }
    const int r = command_steps(text, own, own_count, ask, &step);
    switch (r)
    {
    case MON_COMMAND_DONE:
        if (step.command && strcmp(step.command, "LOGOUT") == 0)
        {
            mon_vtm_invalidate();
            return ND100X_COMMAND_LOGOUT;
        }
        return step.command && strcmp(step.command, "HELP") == 0 ? ND100X_COMMAND_HELP : ND100X_COMMAND_DONE;
    case MON_COMMAND_MODE: /* ndmonlib opened the job: the shell takes its lines (nd100x_ndmon_job_next) */
        if (!s_job_prev_set)
        {
            s_job_prev = mon_file_table_get_console();
            s_job_prev_set = true;
        }
        return ND100X_COMMAND_MODE;
    case MON_COMMAND_EMPTY:
        return ND100X_COMMAND_DONE;
    case MON_COMMAND_HOST:
        out->own_index = step.own_index;
        return ND100X_COMMAND_OWN;
    case MON_COMMAND_NO_ROW:
        if (strcmp(step.command, "RECOVER") == 0)
        {
            return command_program(*step.params == ',' ? step.params + 1 : step.params, out);
        }
        printf("%s: not carried out (no command of this shell)\n", step.command);
        return ND100X_COMMAND_REFUSED;
    case MON_COMMAND_NO_SUCH:
        return command_program(text, out);
    case MON_COMMAND_AMBIGUOUS: /* several of the shell's own */
        printf("AMBIGUOUS COMMAND\n");
        return ND100X_COMMAND_REFUSED;
    default:
        /* Every other answer is named by its number, so an answer this shell does not carry out is
         * never hidden behind an empty reason: MON_COMMAND_NOT_SUPPORTED (-1) with its why, and also
         * RT_LOADER (8), WAIT (9, HOLD) and BINARY (10, LOAD-BINARY, PLACE-BINARY, GOTO-USER), which
         * --shell does not carry out yet (BUGS.md, "Shell: LOAD-BINARY refused with an empty reason"). */
        printf("%s: not carried out (ndmonlib answer %d%s%s)\n", step.command ? step.command : text, r,
               step.why[0] != '\0' ? ": " : "", step.why);
        return ND100X_COMMAND_REFUSED;
    }
}

size_t nd100x_ndmon_own_clash(const char *const *own, size_t own_count)
{
    return mon_command_own_clash(own, own_count);
}

void nd100x_ndmon_parity(int argc, char **argv)
{
    mon_parity_command(stdout, "SHELL-PARITY", argc - 1, argv + 1, 0);
}

void nd100x_ndmon_dump(int argc, char **argv)
{
    (void)mon_dump_command(stdout, argc, argv);
}

bool nd100x_ndmon_is_side_file(const char *name)
{
    return mon_xat_is_side_file(name);
}

void nd100x_ndmon_set_command_line(int argc, char **argv)
{
    /* What device 0 gives a program (MON 1B T 0): the rest of the command line from the space
     * after the program name, then CR (ndmonlib adds the CR). Measured under SINTRAN III VSX/500 L
     * on nd100x, nd-lang probe MONPN: "PMONPN HELLO:C" gave " HELLO:C" CR. This shell splits the
     * line at spaces, so the words are joined again with one space each; what SINTRAN III gives
     * for several spaces in a row was not measured. */
    char line[256];
    size_t n = 0;
    line[0] = 0;
    for (int i = 0; i < argc && argv && argv[i]; i++)
    {
        int w = snprintf(line + n, sizeof line - n, " %s", argv[i]);
        if (w < 0 || (size_t)w >= sizeof line - n) break;
        n += (size_t)w;
    }
    nd100x_ndmon_set_command_text(line);
}

void nd100x_ndmon_set_command_text(const char *text)
{
    mon_set_command_buffer(text ? text : "");
    /* The scratch file is 100B when a program starts (ndmonlib mon_ensure_scratch_file); the
     * end of the program before (MON 0B) closed it, and nd100x_ndmon_enable's file-table
     * reset closed the one mon_init opened. Without it the program's first own file got 100B,
     * where SINTRAN III gives 101B, and PLANC-100-C took its source file for the scratch file. */
    mon_ensure_scratch_file();
}

void nd100x_ndmon_program_loaded(const char *path, uint16_t start)
{
    mon_program_load(MON_CPU_ND100, path, start);
}

static int ndmon_start_program(const char *name, const char *args)
{
    const int r = s_starter ? s_starter(name, args) : -1;
    ndmon_cpu_state()->program_started = (r == 0);
    return r;
}

void nd100x_ndmon_set_starter(Nd100xNdmonStartProgram fn)
{
    s_starter = fn;
    mon_set_start_program(fn ? ndmon_start_program : NULL);
}

static void drop_output(void *host, uint16_t terminal_no, const uint8_t *bytes, size_t count)
{
    (void)host;
    (void)terminal_no;
    (void)bytes;
    (void)count;
}

void nd100x_ndmon_drop_other_terminals(void)
{
    mon_set_terminal_output(drop_output, NULL);
}

uint8_t nd100x_ndmon_typed_byte(uint8_t byte)
{
    return (uint8_t)(mon_terminal_in_byte(NULL, byte) & 0177u);
}

uint8_t nd100x_ndmon_received_byte(uint8_t byte)
{
    /* The byte as the card gives it, with its even-parity bit: SINTRAN III hands a program the byte with
     * that bit (lane 2, DMAC-1915E read HELP CR as 110B 305B 314B 120B 215B; nd-lang
     * docs/measurements/lane-b-round7-2026-12-14.md section 1). mon_terminal_in_byte sets the bit again
     * only for a letter it makes a capital (52B); every other byte it gives back as it came. With bit 7
     * taken off here the shell gave 110B 105B 114B 120B 015B (test_shell_two_programs PARITY). */
    return mon_terminal_in_byte(NULL, byte);
}

bool nd100x_ndmon_job_running(void)
{
    /* also while background termination commands wait (ndmonlib mon_mode_termination_waiting): after a user break
     * with user break enabled they run as the next lines, with no MODE job (ndmonlib BUGS M172; lane 2, nd-lang
     * docs/measurements/termination-handling-lane2-2026-12-20.md section 5) */
    return mon_mode_running() || mon_mode_termination_waiting();
}

int nd100x_ndmon_job_next(char *line, size_t max)
{
    /* The jobs' lines one at a time, a job inside a job first (ndmonlib mon_mode_shell_next; nd-lang
     * docs/ndmon-to-ndmonlib-2026-12-19.md step D); after the last job the console before the first. */
    if (mon_mode_shell_next(line, max, s_job_prev_set ? s_job_prev : NULL, stdout) == 1)
    {
        return 1;
    }
    s_job_prev_set = false;
    return 0;
}

/* The sink of the call log: each call's text to the file, flushed, so a program that hangs or is
 * killed leaves every call it made in the log. */
static void call_log_write(void *host, const char *text, size_t n)
{
    FILE *f = host;
    (void)fwrite(text, 1, n, f);
    (void)fflush(f);
}

int nd100x_ndmon_call_log(const char *path)
{
    FILE *f;
    if (!path || !path[0]) return -1;
    f = fopen(path, "w");
    if (!f) return -1;
    if (mon_call_log_on(mon_session(), "ND-100", call_log_write, f) != 0)
    {
        (void)fclose(f);
        return -1;
    }
    return 0;
}

#else /* no ndmonlib in this build */

/* No ndmonlib: no SINTRAN to take the fault (nd100x_ndmon.h). */
int nd100_mon_glue_protect_violation(Nd100MonGlue *glue, uint16_t pgs, char *why, size_t why_max)
{
    (void)glue;
    (void)pgs;
    (void)why;
    (void)why_max;
    return 0;
}

int nd100_mon_glue_page_fault(Nd100MonGlue *glue, uint16_t pgs, uint16_t at, char *text, size_t text_max,
                              char *why, size_t why_max)
{
    (void)glue;
    (void)pgs;
    (void)at;
    (void)text_max;
    (void)why_max;
    text[0] = '\0';
    why[0] = '\0';
    return 0;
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

uint8_t nd100x_ndmon_typed_byte(uint8_t byte)
{
    return byte;
}

uint8_t nd100x_ndmon_received_byte(uint8_t byte)
{
    return byte;
}

void nd100x_ndmon_set_command_text(const char *text)
{
    (void)text;
}

void nd100x_ndmon_program_loaded(const char *path, uint16_t start)
{
    (void)path;
    (void)start;
}

/* No ndmonlib: no segment table, so no subsystem to enter. */
int nd100x_ndmon_reentrant_enter(unsigned segment, char *why, size_t why_max)
{
    snprintf(why, why_max, "reentrant subsystem segment %o: this nd100x was built without ndmonlib", segment);
    return -1;
}

/* No ndmonlib: no program before left registers. */
int nd100x_ndmon_start_registers(uint16_t xtadlb[6])
{
    (void)xtadlb;
    return 0;
}

void nd100x_ndmon_set_starter(Nd100xNdmonStartProgram fn)
{
    (void)fn;
}

static void no_terminal_types(void)
{
    printf("This nd100x was built without ndmonlib (external/ndmonlib is not checked out); "
           "there are no terminal types.\n");
}

void nd100x_ndmon_set_terminal_type(const char *line, Nd100xNdmonAsk ask)
{
    (void)line;
    (void)ask;
    no_terminal_types();
}

void nd100x_ndmon_get_terminal_type(const char *line, Nd100xNdmonAsk ask)
{
    (void)line;
    (void)ask;
    no_terminal_types();
}

void nd100x_ndmon_terminal_types(void)
{
    no_terminal_types();
}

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
    memset(out, 0, sizeof *out);
    return ND100X_COMMAND_REFUSED;
}

size_t nd100x_ndmon_own_clash(const char *const *own, size_t own_count)
{
    (void)own;
    (void)own_count;
    return 0;
}

void nd100x_ndmon_dump(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    printf("This nd100x was built without ndmonlib: no dumps are written.\n");
}

void nd100x_ndmon_parity(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    printf("This nd100x was built without ndmonlib (external/ndmonlib is not checked out); "
           "SHELL-PARITY is not there. The ndparity program of ndmonlib does the same.\n");
}

bool nd100x_ndmon_is_side_file(const char *name)
{
    (void)name;
    return false;
}

void nd100x_ndmon_set_command_line(int argc, char **argv)
{
    (void)argc;
    (void)argv;
}

void nd100x_ndmon_set_input(Nd100xNdmonReadChar read_char, Nd100xNdmonCharAvailable char_available,
                            Nd100xNdmonInputEnded input_ended, Nd100xNdmonPeekInput peek_input)
{
    (void)read_char;
    (void)char_available;
    (void)input_ended;
    (void)peek_input;
}

int nd100x_ndmon_call_log(const char *path)
{
    (void)path;
    return -1;
}


void nd100_mon_glue_call(void *context, uint16_t mon_number)
{
    Nd100MonGlue *glue = (Nd100MonGlue *)context;
    ndmon_stop(glue, mon_number, "this nd100x was built without ndmonlib (external/ndmonlib is not "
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
    if (cpu_bound())
    {
        cpu_set_mon_handler_ctx(nd100_mon_glue_call, NULL); /* MON stops by name; never level 14 here */
    }
    return false;
}

#endif

void nd100x_ndmon_disable(void)
{
    if (!cpu_bound())
    {
        return;
    }
    cpu_set_mon_handler_ctx(NULL, NULL);
    cpu_set_mon_handler(NULL);
}

/* Each program starts with no reentrant segment in memory and no swap copy (nd100_run_load
 * clears the memory). Built with and without ndmonlib: nd100_run.c calls it in
 * every build, and the fields are the shell's own record for the CPU (NdmonCpuState). */
void nd100x_ndmon_reentrant_forget(void)
{
    NdmonCpuState *const st = ndmon_cpu_state();
    st->reentrant_count = 0;
    st->reentrant_next_page = 0;
    st->swap_valid = false;
    memset(st->overlay_saved, 0, sizeof st->overlay_saved);
}
