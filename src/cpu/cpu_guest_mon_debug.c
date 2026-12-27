/*
 * cpu_guest_mon_debug.c - the guest MON trace and dump (cpu_guest_mon_debug.h). Moved here unchanged
 * from cpu_instr.c (opcode_mon_monitor_call) and cpu.c (cpu_run) (nd-lang
 * docs/ndmon-to-ndmonlib-2026-12-19.md step G).
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cpu_types.h"
#include "cpu_protos.h"
#include "cpu_guest_mon_debug.h"

/* ND100X_GUEST_MON_TRACE: the calls waited for, one per level-1 program (BUGS G1). A program is
 * told by its PCR on level 1 (ring and page-table fields removed, BUGS G2) and its B register: two programs can
 * run the same code at the same P (a shared segment), so the address alone does not say whose
 * answer it is. The A, D and T of the call are kept for the XMSG buffer bytes of MON 200B XFREA,
 * printed at its answer (cpu_guest_mon_xmsg_bytes). */
typedef struct
{
    bool used;
    uint16_t pcr;    /* level 1's PCR at the call, ring and page-table fields removed */
    uint16_t b;      /* B at the call */
    uint16_t ret;    /* the address after the MON */
    uint16_t number; /* the MON number */
    uint16_t a;
    uint16_t d;
    uint16_t t;
} GuestMonPending;

/* 32 was too few for a whole boot: lane 2 boot 25 (SINTRAN III VSX/500 L, base8 pack, the RT programs and two
 * terminals logged in) filled them all, and the answers of SERVER-ADM's two 122B calls were not traced. Each program
 * that has given a MON keeps its slot (a program that ends with its call still waiting keeps it too), so the count
 * grows with the programs a boot runs. 256 covers that; when they are all taken the trace still says so. */
#define GUEST_MON_SLOTS 256
static GuestMonPending s_pending[GUEST_MON_SLOTS];
int g_guest_mon_pending = 0;

/* ND100X_GUEST_MON_TRACE, MON 200B (XMSG): the user buffer of XFWRI (function 7, at the call) and
 * XFREA (function 6, at the answer), and of XFABR (function 18, at the answer: the block read from
 * XMSG's area, address in X, bank in T bits 14-8, as XMSG-COMMAND L03 calls it on lane 2, nd-lang
 * docs/measurements/xfabr-lane2-2026-12-13.md): D bytes at A, as the level-1 program's data
 * references see them (D space). Function number = T bits 5-0, A the buffer, D the byte count
 * (ndmonlib mon_200B_XMSGFunction.c, XFWRI/XFREA; COSMOS Programmer Guide ND-60.164.3 appendix A).
 * At most 1024 bytes are printed; a page not there prints as "--". */
void cpu_guest_mon_xmsg_bytes(const char *tag, uint16_t a, uint16_t d)
{
    const uint16_t n = (d > 1024u) ? 1024u : d;
    fprintf(stderr, "[%s] %u bytes at %06o:", tag, (unsigned)d, (unsigned)a);
    for (uint16_t i = 0; i < n; i++)
    {
        const int w = Dbg_ReadVirtualMemoryDSpace_PIL((uint16_t)(a + i / 2u), 1);
        if (w < 0)
        {
            fprintf(stderr, " --");
        }
        else
        {
            fprintf(stderr, " %02X", (unsigned)((i & 1u) ? (w & 0xFF) : ((w >> 8) & 0xFF)));
        }
    }
    fprintf(stderr, "\n");
}

/* ND100X_GUEST_MON_DUMP, read by cpu_guest_dump_from_env(): the call (-1: none, or dumped already),
 * P (-1: any) and the file. */
static int s_guest_dump_mon = -1;
static long s_guest_dump_p = -1;
static const char *s_guest_dump_file = NULL;
/* ND100X_GUEST_MON_DUMP_NTH=<n, decimal>: dump at the n-th matching MON, not the first (default 1).
 * s_guest_dump_seen counts the matching MONs given so far. */
static long s_guest_dump_nth = 1;
static long s_guest_dump_seen = 0;

void cpu_guest_dump_from_env(void)
{
    const char *e = getenv("ND100X_GUEST_MON_DUMP");
    const char *n = getenv("ND100X_GUEST_MON_DUMP_NTH");
    s_guest_dump_mon = -1;
    s_guest_dump_p = -1;
    s_guest_dump_file = NULL;
    s_guest_dump_nth = 1;
    s_guest_dump_seen = 0;
    if (n && *n)
    {
        char *end = NULL;
        long v = strtol(n, &end, 10);
        if (end == n || *end != '\0' || v < 1)
        {
            /* A count that is not a whole number from 1 up is a typing mistake: say so and dump
             * nothing, rather than dump at some other call. */
            fprintf(stderr, "ND100X_GUEST_MON_DUMP_NTH=%s: not a count from 1 up; no dump\n", n);
            return;
        }
        s_guest_dump_nth = v;
    }
    if (e && strchr(e, ':'))
    {
        s_guest_dump_mon = (int)strtol(e, NULL, 8);
        s_guest_dump_file = strchr(e, ':') + 1;
        const char *at = strchr(e, '@');
        if (at && at < s_guest_dump_file)
        {
            s_guest_dump_p = strtol(at + 1, NULL, 8);
        }
    }
}

void cpu_guest_mon_dump_at(uint16_t operand)
{
    /* ND100X_GUEST_MON_DUMP=<call, octal>[@<P, octal>]:<file>: at the first MON of that number
     * (with @P: at that P, the address after the MON as [GMON] prints it) given by a
     * program (level 1 under SINTRAN III, any level in --shell), the program's memory is
     * written to <file>: 64K words as the program fetches them (normal page table), then 64K
     * words as its data references see them (D space, the alternative page table when status
     * bit 0 is set), each word big-endian. For comparing a program under SINTRAN III with the
     * same program in the shell at the same call. With ND100X_GUEST_MON_DUMP_NTH=<n> the dump is
     * taken at the n-th such MON instead of the first (count the [GMON] lines of a trace run to
     * pick a later call, for example the last 322B of a program). */
    {
        if ((int)(operand & 0xFFu) == __atomic_load_n(&s_guest_dump_mon, __ATOMIC_RELAXED) &&
            (ND100_CPU->mon_handler || ND100_CPU->mon_handler_ctx || CURR_LEVEL == 1) &&
            (s_guest_dump_p < 0 || s_guest_dump_p == (long)gPC) &&
            __atomic_add_fetch(&s_guest_dump_seen, 1, __ATOMIC_ACQ_REL) == s_guest_dump_nth &&
            __atomic_exchange_n(&s_guest_dump_mon, -1, __ATOMIC_ACQ_REL) >= 0)
        {
            FILE *df = fopen(s_guest_dump_file, "wb");
            if (df)
            {
                for (uint32_t pass = 0; pass < 2; pass++)
                {
                    for (uint32_t a = 0; a < 0x10000u; a++)
                    {
                        int w = pass == 0 ? Dbg_ReadVirtualMemoryISpace_PIL(a, (int8_t)CURR_LEVEL)
                                          : Dbg_ReadVirtualMemoryDSpace_PIL(a, (int8_t)CURR_LEVEL);
                        if (w < 0) w = 0xFFFF; /* no page there: 177777B, not a word of memory */
                        fputc((w >> 8) & 0xFF, df);
                        fputc(w & 0xFF, df);
                    }
                }
                fclose(df);
            }
        }
    }
}

/* The PCR bits that stay the same while one program runs on level 1. Left out (BUGS G2):
 * - the ring bits 0-1: a fetch from a page of a lower ring lowers the ring (cpu_types.h BKPT_PCR_MASK);
 * - the page-table fields, bits 7-14: APT bits 7-8 and PT bits 9-10, or with 16 page tables (bit 2)
 *   APT bits 7-10 and PT bits 11-14 (cpu_mms.c pcr_page_table). MON 33B (AltPageTable) and 34B
 *   (NormalPageTable) change them between the call and the answer, so with them kept the answer of
 *   those calls was never traced (lane 2 boot 339: 7055 MON 33B, no answer traced).
 * What is left (bit 2, the level bits 3-6, bit 15) and B tell the programs apart (BUGS G1). */
#define GUEST_MON_PCR_KEEP 0x807Cu

static uint16_t level1_pcr(void)
{
    return (uint16_t)(g_reg->reg_PCR[1] & GUEST_MON_PCR_KEEP);
}

void cpu_guest_mon_trace_call(uint16_t operand)
{
    /* ND100X_GUEST_MON_TRACE set: one line on stderr for each MON a program on level 1
     * (the background programs of SINTRAN III) gives, with the registers as they are
     * at the MON, so a program's calls under SINTRAN can be compared with the shell's
     * ND100X_MON_TRACE. Only the call is shown; SINTRAN answers it later. */
    static int guest_trace = -1;
    if (guest_trace < 0)
        guest_trace = getenv("ND100X_GUEST_MON_TRACE") != NULL;
    if (guest_trace && CURR_LEVEL == 1)
    {
        fprintf(stderr, "[GMON %oB] P=%06o A=%06o D=%06o T=%06o X=%06o B=%06o L=%06o\n",
                (unsigned)(operand & 0xFFu), (unsigned)gPC, (unsigned)gA, (unsigned)gD,
                (unsigned)gT, (unsigned)gX, (unsigned)gB, (unsigned)gL);
        /* cpu_run prints the registers when this program runs again on level 1 at P (here the
         * address after the MON) or P+1 (the skip return): what SINTRAN answered. A program
         * waits for one call at a time, so a new call of the same program takes its slot. */
        uint16_t pcr = level1_pcr();
        int slot = -1;
        for (int i = 0; i < GUEST_MON_SLOTS; i++)
        {
            if (s_pending[i].used && s_pending[i].pcr == pcr && s_pending[i].b == gB)
            {
                slot = i;
                break;
            }
            if (!s_pending[i].used && slot < 0)
            {
                slot = i;
            }
        }
        if (slot < 0)
        {
            /* Said, not dropped quietly: the answer of this call will not be traced. */
            fprintf(stderr, "[GMON] %d calls already waited for: the answer of %oB is not traced\n",
                    GUEST_MON_SLOTS, (unsigned)(operand & 0xFFu));
        }
        else
        {
            if (!s_pending[slot].used)
            {
                g_guest_mon_pending++;
            }
            s_pending[slot].used = true;
            s_pending[slot].pcr = pcr;
            s_pending[slot].b = gB;
            s_pending[slot].ret = gPC;
            s_pending[slot].number = (uint16_t)(operand & 0xFFu);
            s_pending[slot].a = gA;
            s_pending[slot].d = gD;
            s_pending[slot].t = gT;
        }
        if ((operand & 0xFFu) == 0200u && (gT & 077u) == 7u)
        {
            cpu_guest_mon_xmsg_bytes("GXFWRI", gA, gD);
        }
    }
}

void cpu_guest_mon_trace_return(uint16_t pre_pc, uint16_t pre_pil)
{
    /* The registers when the level-1 program that gave a MON runs again, at the address after it
     * (P+1) or the skip (P+2). Only that program: same PCR and B as at the call (BUGS G1). */
    if (pre_pil != 1)
    {
        return;
    }
    uint16_t pcr = level1_pcr();
    for (int i = 0; i < GUEST_MON_SLOTS; i++)
    {
        GuestMonPending *w = &s_pending[i];
        if (!w->used || w->pcr != pcr || w->b != gB ||
            (pre_pc != w->ret && pre_pc != (uint16_t)(w->ret + 1u)))
        {
            continue;
        }
        fprintf(stderr, "[GRET %oB] %s A=%06o D=%06o T=%06o X=%06o\n", (unsigned)w->number,
                pre_pc == w->ret ? "P+1" : "skip", (unsigned)gA, (unsigned)gD, (unsigned)gT,
                (unsigned)gX);
        if (w->number == 0200u && (w->t & 077u) == 6u)
        {
            cpu_guest_mon_xmsg_bytes("GXFREA", w->a, w->d);
        }
        if (w->number == 0200u && (w->t & 077u) == 022u)
        {
            cpu_guest_mon_xmsg_bytes("GXFABR", w->a, w->d);
        }
        w->used = false;
        g_guest_mon_pending--;
        return;
    }
}
