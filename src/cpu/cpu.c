/*
 * cpu.c - CPU execution loop, instruction dispatch, throttling, trace ring and debugger hooks.
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Copyright (c) 2006 Per-Olof Astrom
 * Copyright (c) 2006-2008 Roger Abrahamsson
 * Copyright (c) 2008 Zdravko
 * Copyright (c) 2025 Ronny Hansen
 *
 * This file is originated from the nd100em project.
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


// CPU throttle: match emulated time to wall clock
// When enabled, sleeps to maintain target instruction rate.
#include <stdint.h>
#include <stdbool.h>
#include <stdarg.h>
#if defined(_WIN32) || defined(_WIN64)
#include <windows.h>
#include "qpc_time.h"
#else
#include <time.h>
#endif
static bool cpu_throttle_enabled = false;
// Default matches the documented -Z/--throttle default (README/help): 0.5275 MHz,
// which makes the ticks-mode RTC (one pulse per 10550 instructions) exactly 50 Hz
// real-time. NOTE: an earlier comment claimed "SINTRAN dat matches wall clock at
// 1.125 MHz"; that contradicts the 10550-instruction RTC period (1.125 MHz gives
// 106.6 Hz) and was not re-verified - changed to 0.5275 by decision 27-JUL-2026.
static double cpu_throttle_mhz = 0.5275;

// High-resolution clock for throttle timing
static uint64_t throttle_get_ns(void)
{
#if defined(_WIN32) || defined(_WIN64)
    static LARGE_INTEGER freq = {0};
    if (freq.QuadPart == 0)
    {
        QueryPerformanceFrequency(&freq);
    }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return qpc_ticks_to_ns((uint64_t)now.QuadPart, (uint64_t)freq.QuadPart);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#endif
}


#include <stddef.h>
#include <string.h>
#include <stdlib.h> /* getenv() - ND100X_CPUTYPE override, see cpu_set_type_from_env() */
#include <setjmp.h>
#ifndef __EMSCRIPTEN__
#include <unistd.h>
#endif


#include "cpu_types.h"
#include "cpu_protos.h"
#include "cpu_calls.h"
#include "cpu_guest_mon_debug.h" /* ND100X_GUEST_MON_TRACE */
#include "cpu_recorder.h"
#include "atomic_compat.h"
#include "log.h"

/**
 * @brief Append one formatted fragment to a line being assembled in a buffer.
 * @details The diagnostic dumps below build a line from several pieces, some of
 *          them in a loop, and emit the finished line with a single LOG() call.
 *          Writing each piece with its own LOG() would give every fragment its
 *          own level prefix and its own newline, which breaks the column layout.
 * @param buf  Buffer holding the line so far.
 * @param size Size of buf in bytes, including room for the terminator.
 * @param at   Number of bytes already in buf; pass 0 for the first fragment.
 * @param fmt  printf-style format for this fragment.
 * @param ...  Arguments consumed by the conversions in fmt.
 * @return New length of the line, never more than size - 1. Once the buffer is
 *         full the return value stops growing and later fragments are dropped,
 *         so the caller needs no length check of its own.
 */
static int line_append(char *buf, size_t size, int at, const char *fmt, ...)
    ND_PRINTF_FUNC(4, 5);

static int line_append(char *buf, size_t size, int at, const char *fmt, ...)
{
    va_list ap;
    int room;
    int n;

    if (at < 0 || (size_t)at >= size)
    {
        return (int)size - 1;
    }
    room = (int)size - at;
    va_start(ap, fmt);
    n = vsnprintf(buf + at, (size_t)room, fmt, ap);
    va_end(ap);
    if (n < 0)
    {
        return at;
    }
    if (n >= room)
    {
        return (int)size - 1; /* truncated: the buffer is now full */
    }
    return at + n;
}

/* Forward declarations for ring buffer diagnostics */
void cpu_ring_dump(void);


#include "../machine/machine_types.h"
#include "../machine/machine_protos.h"


/* The debugger's functions the CPU calls (CpuDebuggerHooks, cpu_types.h). The debugger
 * gives them with debugger_install(); the CPU library does not link the debugger itself. */
static const CpuDebuggerHooks *s_debugger_hooks = NULL;

void cpu_set_debugger_hooks(const CpuDebuggerHooks *hooks)
{
    s_debugger_hooks = hooks;
}


// Global CPU variable definitions
#ifndef ND100X_CPU_LOCAL
Ndram g_volatile_memory;
#endif

/*
 * The CPU model this emulator presents to the guest.
 *
 * WHY THIS MATTERS: Setup_Instructions() gates whole instruction groups on this value,
 * and the guest software detects the CPU by *probing* those instructions.  The TPE
 * "INSTRUCTION" diagnostic executes VERSN (140133) at PC 003774 before it prints its
 * "CPU type.............:" line: if VERSN traps as an illegal instruction the program
 * concludes it is running on an ND-100, otherwise on an ND-110/ND-120 (SINTRAN's SYSEVAL
 * in PH-P2-OPPSTART.NPL:3467-3532 uses the same probe-and-trap technique for its
 * HWINFO(0) family/instruction-set bytes).
 *
 * This used to be a plain uninitialised global, i.e. 0 == ND1.  That silently disabled
 * EVERY ND-110-gated registration below (VERSN, the 14050x/14051x S3SEG group and the
 * 14070x bank group), so nd100x could ONLY ever identify as an ND-100/CX - which is
 * exactly what TPE's INSTRUCTION printed ("ND-100/CX upgraded for 16 PITs").
 *
 * It is now an explicit, run-time-selectable value (ND100X_CPUTYPE, see
 * cpu_set_type_from_env()).  Setting ND110CX makes TPE report "CPU type: ND-110/CX" and
 * run the ND-110 variants of its subtests - verified clean, zero "*** ERROR ***".
 *
 * The DEFAULT is ND110CX (Phase 6).  It used to be ND100CX, because under ND110CX SINTRAN
 * takes its ND-110 segment-handling path (WGLOB/RGLOB/INSPL/REMPL/ENPT/CLPT plus the
 * 14070x bank group) and used to live-lock in an ENPT/CLPT retry loop before the banner.
 * That live-lock (ledger B26) was root-caused and fixed - CLPT in save mode was not
 * clearing the page-table entry - so SINTRAN III now boots from SMD under ND110CX with the
 * ND-110 group live.  Defaulting to ND110CX is the point of Phase 6: nd100x and RetroCore
 * must run the IDENTICAL instruction set in their normal configuration.
 *
 * ND100X_CPUTYPE remains a full run-time override in BOTH directions (including selecting
 * ND100CX again) - see cpu_set_type_from_env().
 */
CpuType g_current_cpu_type = ND110CX;

/* Which FPP is installed. Default is the standard 48-bit unit so existing
 * boots, images and tests keep today's behaviour; the 32-bit option is
 * selected with [machine] fpp = 32 or the --fpp=32 command line flag. */
FppType g_current_fpp_type = FPP48;

// Installed main-memory size in 16-bit WORDS. Default 4 MB (4 MW = 2097152 words);
// overridden at start-up by --memory / the .ini memory= key (range 1..16 MB). The
// backing VolatileMemory array is always the 16 MB maximum; this caps how much is
// actually installed/visible (see the `addr >= ND_Memsize` guards in cpu_mms.c).
uint32_t g_nd_memsize = 4u * ND_WORDS_PER_MB; // 2097152 words


#ifdef ND100X_CPU_LOCAL
_Thread_local Nd100Cpu *t_nd100_cpu;
#else
Nd100Cpu g_nd100_cpu;
#endif

int g_disasm = 0;
int g_cpu_trace = 0;

/*
 * BSD kernel-stack high-water tracking (--bsd-debug).
 * The ND-100 2.11BSD port keeps the per-process kernel stack in a fixed
 * virtual window: u-area base 0xE400 (0162000) .. KERN_STOP 0172000, and
 * csav only allows frames >= 0164114.  When running kernel code (PIL >= 2),
 * the B register is the current kernel frame pointer; its minimum value is
 * the deepest frame reached = the stack high-water.  used = KERN_STOP - min.
 */
int g_bsd_debug = 0;
// clang-format off
#define BSD_KSTK_BASE  0162000      /* u-area base (0xE400) */
#define BSD_KSTK_TOP   0170000      /* KERN_STOP (0xF000, USIZE=3/KERN_SSIZE=1) */
// clang-format on
static unsigned short s_bsd_kstk_min = BSD_KSTK_TOP;
uint64_t g_cpu_max_instr = 0;
int g_cpu_breakpoint_enabled = 0;
uint16_t g_cpu_breakpoint_addr = 0;
int g_cpu_ring_dump_size = 0;


/* Instruction handling array */


/* ND-110 opcode trace: 0 = off, 1 = on. Set by cpu_trace_nd110_set(); see do_op(). */
static int nd110_trace_enabled = 0;

/*
 * Destination of the ND-110 trace.  Defaults to stdout, but when --trace-nd110=FILE
 * (or [runtime] trace_nd110 = FILE) names a path the trace is written THERE instead.  That matters for the console-driven
 * diagnostics (TPE, the SINTRAN SMD boot): those sessions are read back out of the Windows
 * console SCREEN BUFFER, so a trace on stdout scrolls the guest's own output away.  Writing
 * the trace to a side file keeps the screen pristine while still capturing every opcode.
 */
FILE *g_nd110_trace_fp = NULL;

/**
 * @brief Turn the ND-110 opcode trace on (--trace-nd110[=FILE]).
 * @param path File to write the trace to; NULL or "" writes to stdout.
 * @return 0, or -1 if the file could not be opened (the trace stays off).
 */
int cpu_trace_nd110_set(const char *path)
{
    FILE *fp = stdout;
    if (path != NULL && path[0] != '\0')
    {
        fp = fopen(path, "w");
        if (fp == NULL)
        {
            return -1;
        }
    }
    g_nd110_trace_fp = fp;
    nd110_trace_enabled = 1;
    return 0;
}

/*
 * Float instruction log ([runtime] trace_float = FILE, --trace-float=FILE).
 *
 * One line for every FAD, FSB, FMU, FDV, LDF, STF, NLZ and DNZ the guest executes, with the
 * operands going in and the result coming out, so every float result can be worked out again
 * from the log alone and compared with the manual (ND-06.014). Written to find out why
 * NOTIS-BG plots every numeric category at X = 0. NULL = off; when off the only cost is one
 * pointer test per instruction.
 *
 * Line format (all numbers octal except n and sc, which are decimal):
 *   FLT n=<instructions so far> pil=<level> pcr=<paging control register of the level>
 *       p=<address of the instruction> op=<instruction word> <name>
 *       ea=<effective address> apt=<0|1: alternative page table used>   (not for NLZ/DNZ)
 *       sc=<signed scale>                                               (NLZ/DNZ only)
 *       mem=<the words at ea after the instruction; 3, or 2 for 32-bit arithmetic>
 *       in=<T A D before> out=<T A D after> sts=<low status byte before>,<after>
 * In the low status byte TG (the rounding indicator) is bit 1 and Z (error) is bit 3.
 *
 * A float instruction that page-faults leaves through longjmp() before its line is written
 * and is logged when it runs again, so each logged line is one finished instruction.
 */
static FILE *s_float_trace_fp = NULL;

/**
 * @brief Turn the float instruction log on ([runtime] trace_float, --trace-float).
 * @param path File to write to; NULL or "" writes to stdout.
 * @return 0, or -1 if the file could not be opened (the log stays off).
 */
int cpu_trace_float_set(const char *path)
{
    FILE *fp = stdout;

    cpu_trace_float_close();
    if (path != NULL && path[0] != '\0')
    {
        fp = fopen(path, "w");
        if (fp == NULL)
        {
            return -1;
        }
        /* Line buffered: the file is complete up to the last instruction at any moment, so
         * its size can be noted before a guest action and the new lines read after it. */
        setvbuf(fp, NULL, _IOLBF, 0);
    }
    s_float_trace_fp = fp;
    return 0;
}

/**
 * @brief Turn the float instruction log off and close its file.
 */
void cpu_trace_float_close(void)
{
    if (s_float_trace_fp != NULL && s_float_trace_fp != stdout)
    {
        fclose(s_float_trace_fp);
    }
    s_float_trace_fp = NULL;
}

/* The name of a float instruction word, or NULL when the word is not one. The encodings are
 * the ones cpu_instructions() registers: the six memory-reference instructions have their
 * opcode in the top five bits, NLZ and DNZ in the top eight (the low byte is the scale). */
static const char *float_trace_name(uint16_t operand)
{
    switch (operand & 0xF800)
    {
    case 0030000:
        return "STF";
    case 0034000:
        return "LDF";
    case 0100000:
        return "FAD";
    case 0104000:
        return "FSB";
    case 0110000:
        return "FMU";
    case 0114000:
        return "FDV";
    default:
        break;
    }
    if ((operand & 0xFF00) == 0151400)
    {
        return "NLZ";
    }
    if ((operand & 0xFF00) == 0152000)
    {
        return "DNZ";
    }
    return NULL;
}

/* Runs one float instruction and writes its log line. */
static void float_trace_run(uint16_t operand, const char *name)
{
    int pil = gPIL;
    uint16_t p = (uint16_t)(gPC - 1);
    uint16_t t0 = gT;
    uint16_t a0 = gA;
    uint16_t d0 = gD;
    unsigned sts0 = gSTSr & 0xFF;
    bool conversion = (operand & 0xF800) == 0150000; /* NLZ / DNZ: no memory operand */

    g_instr_funcs[operand](operand);

    if (conversion)
    {
        fprintf(s_float_trace_fp,
                "FLT n=%llu pil=%d pcr=%06o p=%06o op=%06o %s sc=%d in=%06o %06o %06o "
                "out=%06o %06o %06o sts=%03o,%03o\n",
                (unsigned long long)g_instr_counter, pil, g_reg->reg_PCR[pil], p, operand, name,
                (int)(signed char)(operand & 0xFF), t0, a0, d0, gT, gA, gD, sts0, gSTSr & 0xFF);
        return;
    }

    /* The words at the effective address. The instruction has just read or written them, so
     * reading them again cannot fault. With the 32-bit float option the four arithmetic
     * instructions use two words only; the third is NOT read here, because it may sit on a
     * page the instruction never touched. LDF and STF always move three words. */
    bool three = g_current_fpp_type == FPP48 || (operand & 0xF000) == 0030000;
    uint16_t m0 = cpu_memory_read(gEA + 0, gUseAPT);
    uint16_t m1 = cpu_memory_read(gEA + 1, gUseAPT);

    if (three)
    {
        uint16_t m2 = cpu_memory_read(gEA + 2, gUseAPT);
        fprintf(s_float_trace_fp,
                "FLT n=%llu pil=%d pcr=%06o p=%06o op=%06o %s ea=%06o apt=%d mem=%06o %06o %06o "
                "in=%06o %06o %06o out=%06o %06o %06o sts=%03o,%03o\n",
                (unsigned long long)g_instr_counter, pil, g_reg->reg_PCR[pil], p, operand, name,
                gEA, gUseAPT ? 1 : 0, m0, m1, m2, t0, a0, d0, gT, gA, gD, sts0, gSTSr & 0xFF);
    }
    else
    {
        fprintf(s_float_trace_fp,
                "FLT n=%llu pil=%d pcr=%06o p=%06o op=%06o %s ea=%06o apt=%d mem=%06o %06o "
                "in=%06o %06o %06o out=%06o %06o %06o sts=%03o,%03o\n",
                (unsigned long long)g_instr_counter, pil, g_reg->reg_PCR[pil], p, operand, name,
                gEA, gUseAPT ? 1 : 0, m0, m1, t0, a0, d0, gT, gA, gD, sts0, gSTSr & 0xFF);
    }
}

void cpu_do_op(uint16_t operand, bool is_exr)
{

    if (!is_exr)
    {
        gPC++; // Move P before starting instruction. (but not if executed from register)
    }

    if (g_instr_funcs[operand] == NULL)
    {
        cpu_illegal_instr(operand);
        return;
    }

    /*
     * ND-110 trace (--trace-nd110[=FILE]): log every execution of an ND-110-only opcode
     * (VERSN, the 1403xx S3SEG group, the 14050x/14051x group and the 14070x bank group).
     * Used to see which of them the guest actually reaches when the CPU presents as
     * ND-110/CX.
     */
    if (nd110_trace_enabled)
    {
        if (operand == 0140133 || (operand >= 0140300 && operand <= 0140304) ||
            (operand >= 0140500 && operand <= 0140517) ||
            (operand >= 0140700 && operand <= 0140777))
        {
            fprintf(g_nd110_trace_fp,
                    "ND110OP %06o at %06o A=%06o T=%06o X=%06o D=%06o B=%06o STBNK=%06o STSRT=%06o "
                    "CMBUK=%06o\n",
                    operand, (uint16_t)(gPC - 1), gA, gT, gX, gD, gB, gSTBNK, gSTSRT, gCMBUK);
            fflush(g_nd110_trace_fp);
        }
    }

    /* Float instruction log ([runtime] trace_float): run the instruction through the logger. */
    if (s_float_trace_fp != NULL)
    {
        const char *float_name = float_trace_name(operand);
        if (float_name != NULL)
        {
            float_trace_run(operand, float_name);
            return;
        }
    }

    g_instr_funcs[operand](operand); /* call using a function pointer from the array
                   this way we are as flexible as possible as we
                   implement io calls. */
}


/* Calculates the effective address to use.
 * Uses MemoryRead to do this so we get the Page Table handling
 * done correctly. Also sets the bool use_apt points to, to tell caller what PT
 * to use for the actual use of the address supplied
 * See Manual ND.06.014, Page 34
 */
uint16_t cpu_get_effective_addr(uint16_t instr, bool *use_apt)
{
    int disp = cpu_sign_extend(instr & 0xFF);
    uint16_t eff_addr;

    uint16_t p = (gPC - 1) & 0xFFFF;

    switch ((instr >> 8) & 0x07)
    {
    case 0: /* (P) + disp */
        eff_addr = p + disp;
        *use_apt = false;
        break;
    case 1: /* (B) + disp */
        eff_addr = gB + disp;
        *use_apt = true;
        break;
    case 2: /* ((P) + disp) */
        eff_addr = p + disp;
        eff_addr = mms_read_indirect_virtual_memory(eff_addr, false);
        *use_apt = true;
        break;
    case 3: /* ((B) + disp) */
        eff_addr = gB + disp;
        eff_addr = mms_read_indirect_virtual_memory(eff_addr, true);
        *use_apt = true;
        break;
    case 4: /* (X) + disp */
        eff_addr = gX + disp;
        *use_apt = true;
        break;
    case 5: /* (B) + disp + (X) */
        eff_addr = gB + gX + disp;
        *use_apt = true;
        break;
    case 6: /* ((P) + disp) + (X) */
        eff_addr = p + disp;
        eff_addr = gX + mms_read_indirect_virtual_memory(eff_addr, false);
        *use_apt = true;
        break;
    case 7: /* ((B) + disp) + (X) */
        eff_addr = (gB + disp) & 0xFFFF;
        eff_addr = gX + mms_read_indirect_virtual_memory(eff_addr, true);
        *use_apt = true;
        break;
    default: /* not reached: the mode field is 3 bits and all 8 values are handled */
        eff_addr = 0;
        break;
    }
    return eff_addr;
}


// Calculate internal Interrupt
/// <summary>
/// IIC - Internal Interrupt Code
///
/// This register will hold a code between 0 - 12 (oct), which will identify the internal source for the interrupt.
/// Priority encoded IID | IIE
/// </summary>
///
///                   (oct)
///      | IED bit  | IIC code |
///  ----+----------+----------+------------------------------------------------------------------------
///  n/a |   0      |    0     | Not assigned
///  MC  |   1      |    1     | Monitor Call
///  PV  |   2      |    2     | Protect Violation. Page number is found in the Paging Status Register.
///  PF  |   3      |    3     | Page fault. Page not in memory.
///  II  |   4      |    4     | lllegal instruction. Not implemented instruction.
///  Z   |   5      |    5     | Error indicator. The Z indicator is set.
///  PI  |   6      |    6     | Privileged instruction.
///  IOX |   7      |    7     | IOX error. No answer from external device.
///  PTY |   8      |    10    | Memory parity error
///  MOR |   9      |    11    | Memory out of range Addressing non-existent memory.
///  POW |   10     |    12    | Power fail interrupt
///  ----+----------+----------+------------------------------------------------------------------------
uint16_t cpu_calc_iic(void)
{
    uint16_t priority_code = gIID & gIIE;
    if (priority_code == 0)
    {
        return 0;
    }


    for (int i = 10; i >= 0; i--)
    {
        if ((priority_code & (1 << i)) != 0)
        {
            return (uint16_t)i;
        }
    }
    return 0;
}


/*
 * Recalculate internal interrupt bits
 * Updates gIID, gPID and gPK
 */
static void recalc_internal_interrupt_bits(void)
{
    // Check for Z (error) flag
    if (cpu_getbit(_STS, STS_ERROR_INDICATOR))
    {
        gIID |= 1 << 5;
    }

    if ((gIID & gIIE) != 0)
    {
        // Set PID bit 14 to trigger LVL change to 14
        gPID |= (1 << 14);
        gIIC = cpu_calc_iic();
        gCHKIT =
            true; // removing this makes sintran crash during boot  // System malfunction. Sintran halt in ERRFATAL. L-reg: 042713
    }
}

// Calculate PK based on PID and PIE
static void calc_pk(void)
{
    // Recalculate PK based on PID and PIE
    int lvl;
    uint16_t i;
    gPK = 0;
    i = gPIE & gPID;

    if (i)
    {
        // Check for detected and enabled bits. Highest bits has highest priority
        for (lvl = 15; lvl >= 0; lvl--)
        {
            if (i & 1 << lvl)
            {
                gPK = lvl;
                return;
            }
        }
    }
}

/*
 * Internal interrupt setting routine.
 * IN: interrupt level and possible subbitfield
 * for those levels that has that. (LVL 14).
 */
void cpu_interrupt(uint16_t lvl, uint16_t sub)
{
    /* MPV, PF, illegal instruction and memory out of range of a monitor call's own access */
    if (ND100_CPU->in_mon_call && lvl == 14 &&
        (sub & ((1u << 2u) | (1u << 3u) | (1u << 4u) | (1u << 9u))) != 0)
    {
        if (ND100_CPU->mon_call_fault == 0)
        {
            ND100_CPU->mon_call_fault = sub;
        }
        return;
    }

    if (lvl == 14)
    {
        // Diagnostic: log internal interrupts that would cause TDTLEV ERRFATAL
        // SINTRAN expects internal interrupts only from levels 6-11 (RT program levels)
        // Levels 0-5 and 12-15 cause ERRFATAL
        //
        // static const char *iic_names[] = {
        //  "n/a", "MC", "MPV", "PF", "II", "Z", "PI", "IOX", "PTY", "MOR", "POW"
        // };
        // int iic_bit = -1;
        // for (int b = 10; b >= 0; b--) {
        //  if (sub & (1 << b)) { iic_bit = b; break; }
        // }
        // const char *iic_name = (iic_bit >= 0 && iic_bit <= 10) ? iic_names[iic_bit] : "?";
        //
        // // Log internal interrupts on device levels (12-15) that cause TDTLEV ERRFATAL
        // if (gPIL >= 12)
        // {
        //      iic_name, sub, gPIL, gPC, gPVL);
        // }

        gIID |= sub;
        if (gIID & gIIE)
        {
            gPID |= (1 << 14);
        }
    }
    else
    {
        gPID |= (1 << lvl);
    }

    recalc_internal_interrupt_bits();

    // Check for MPV (bit 2), PF (bit 3), or illegal instruction (bit 4)
    if (lvl == 14 && (sub & ((1 << 2) | (1 << 3) | (1 << 4))))
    {
        if (g_cpu_trace)
        {
            LOG(LOG_CAT_CPU, LOG_INFO,
                "*** TRAP lvl=14 sub=%d(0x%x) P=%06o PGS=%04x PEA=%06o PIL=%d MMU=%d %s%s%s", sub,
                sub, gPC, gPGS, gPEA, gPIL, STS_PAGING_ON_IS_SET, (sub & (1 << 2)) ? "MPV " : "",
                (sub & (1 << 3)) ? "PF " : "", (sub & (1 << 4)) ? "ILL " : "");
        }
        if (ND100X_HOT_TRACE && Log_IsEnabled(LOG_CAT_TRAP, LOG_TRACE))
        {
            log_write(LOG_CAT_TRAP, LOG_TRACE, "TRAP at P:[%6o], sub=%d", gPC, sub);
        }
        /* A TSET whose access faulted is leaving through here with the memory
         * lock taken. Give it back first - nothing after the jump would. */
        mms_tset_lock_end();
        longjmp(ND100_CPU->trap, 1); // Jump back to cpurun() in cpu_thread
    }
}

void cpu_device_interrupt(uint16_t interrupt_bits)
{
    ND100_CPU->last_device_irq_bits = interrupt_bits;

    // Only process bits 10-13 and 15 for device interrupts
    uint16_t valid_bits = interrupt_bits & 0xBC00; // Mask for bits 10-13,15 (0b1111010000000000)

    uint16_t tmp = gPID;

    // clear gIID bits 10-13,15
    gPID &= ~valid_bits;

    // set gIID bits from device(s)
    gPID |= valid_bits;

    if (tmp != gPID)
    {
        gCHKIT = true; // Check if we need to update PK based on new interrupts
    }
}


/*
 * Routine that handles phys mem writes and shadow memory.
 */
void cpu_phys_mem_write(uint16_t value, uint32_t addr)
{
    mms_write_physical_memory(addr, value, false); // in cpu_mms.c
    return;
}

/*
 * Routine that handles phys mem reads and shadow memory.
 */
uint16_t cpu_phys_mem_read(uint32_t addr)
{
    return mms_read_physical_memory(addr, false); // in cpu_mms.c
}

#ifdef WITH_DEBUGGER
/*
 * Common handling when a memory watchpoint matches.
 * With a debugger attached, enter CPU_BREAKPOINT so DAP can report and resume.
 * Without a debugger (CLI --watch), halt the machine like the -B breakpoint does.
 */
/* The last watchpoint hit, for a front end that reports why the CPU stopped (the shell's run,
 * nd100_run_execute): address, write or read, and P at the access. */
/// @brief The last watchpoint hit: address, whether it was a write, and P at the access.
void cpu_get_last_watch_hit(uint32_t *addr, bool *is_write, uint16_t *pc)
{
    *addr = ND100_CPU->watch_hit_addr;
    *is_write = ND100_CPU->watch_hit_write;
    *pc = ND100_CPU->watch_hit_pc;
}

void cpu_watchpoint_triggered(uint32_t addr, bool is_write)
{
    ND100_CPU->watch_hit_addr = addr;
    ND100_CPU->watch_hit_write = is_write;
    ND100_CPU->watch_hit_pc = gPC;
    cpu_set_stop_reason(STOP_REASON_DATA_BREAKPOINT);
    cpu_set_run_mode(CPU_BREAKPOINT);
    bkpt_step_end(); // a step that was running is over
    if (!gDebuggerEnabled)
    {
        /* WARN, not INFO: the default level is *:warn, and at INFO a stop asked for with --watch
         * printed nothing at all (the run just ended). */
        LOG(LOG_CAT_CPU, LOG_WARN, "--- CPU stopped: watchpoint %s at %06o (PC=%06o) ---",
            is_write ? "write" : "read", addr, gPC);
        /* Caller frame context: B, B[-1]=NNN (frame size), and a window
         * so the offending .word NNN and arg-store offset can be read
         * directly instead of reconstructed. D-space (UseAPT=true). */
        {
            char line[128];
            int at = 0;
            int i;
            at = line_append(line, sizeof(line), at, "B=%06o  frame[B-2..B+4]:", gB);
            for (i = -2; i <= 4; i++)
            {
                at = line_append(line, sizeof(line), at, " %06o",
                                 (unsigned short)mms_read_virtual_memory((gB + i) & 0xFFFF, true));
            }
            (void)line_append(line, sizeof(line), at, "  (B[-1]=NNN)");
            LOG(LOG_CAT_CPU, LOG_WARN, "%s", line);
        }
        cpu_ring_dump();
        cpu_set_run_mode(CPU_SHUTDOWN);
    }
}
#endif

/*
 * Write a word to memory.
 * Here we implement all Memory Management System functions.
 */
void cpu_memory_write(uint16_t value, uint16_t addr, bool use_apt, uint8_t byte_select)
{
#ifdef WITH_DEBUGGER
    // Hot path: counter check -> bitmap check -> slow path
    // Cost when no watchpoints: 1 int compare (branch predictor: always not-taken)
    // Cost when watchpoints active but addr miss: + 1 byte load + 1 bit test
    if (CPU_DEBUGGER_HERE && g_watchpoint_count > 0 && (g_watchpoint_bitmap[addr >> 3] & (1 << (addr & 7))) &&
        (g_watchpoint_min_value == 0 || value >= (uint16_t)g_watchpoint_min_value) &&
        bkpt_watchpoint_check_slow(addr, true, use_apt))
    {
        cpu_watchpoint_triggered(addr, true);
    }
#endif
    mms_write_virtual_memory(addr, value, use_apt, byte_select); // in cpu_mms.c
}

/*
 * Read a word from memory.
 * Here we implement all Memory Management System functions.
 */
uint16_t cpu_memory_read(uint16_t addr, bool use_apt)
{
#ifdef WITH_DEBUGGER
    if (CPU_DEBUGGER_HERE && g_watchpoint_count > 0 && (g_watchpoint_bitmap[addr >> 3] & (1 << (addr & 7))) &&
        bkpt_watchpoint_check_slow(addr, false, use_apt))
    {
        cpu_watchpoint_triggered(addr, false);
    }
#endif
    return mms_read_virtual_memory(addr, use_apt); // in cpu_mms.c
}

static uint16_t memory_fetch(uint16_t addr, bool use_apt)
{
    return mms_fetch_virtual_memory(addr, use_apt); // in cpu_mms.c
}

/// @brief Check if we need to switch runlevel
/// @return Returns true if a switch was made, false otherwise
static bool check_and_switch(void)
{
    if (gCHKIT)
    {
        gCHKIT = false; // reset flag

        // recalc internal interrupt bits
        recalc_internal_interrupt_bits();

        if (!STS_INTERRUPT_ON_IS_SET)
        {
            return false;
        }

        calc_pk();

        if (gPK != gPIL)
        {
            cpu_set_pil(gPK); /* Change to new runlevel */

            if (ND100X_HOT_TRACE && Log_IsEnabled(LOG_CAT_PKSWITCH, LOG_TRACE))
            {
                bool is_rtc = ((gPVL == 13) || (gPIL == 13));
                if (!is_rtc)
                {
                    log_write(LOG_CAT_PKSWITCH, LOG_TRACE, "Switched from %d P[%6o] to %d P[%6o]",
                              gPVL, g_reg->reg[gPVL][_P], gPIL, g_reg->reg[gPIL][_P]);
                    log_write(LOG_CAT_PKSWITCH, LOG_TRACE, "New pc after switch %6o", gPC);
                }
            }
            return true;
        }
    }
    return false;
}


// To reduce host load, we enable sleeping when the ND CPU is idle
// The ND CPU is idle when running in level 0 in SINTRAN.
// We detect that the CPU is idle by checking the gPIL register is == 0
// But we only activate sleep when the CPU is idle for a while, and after it has been in another PIL level to achieve a quick boot.

// THE SAME RULE, SOONER, WHEN THE MACHINE IS KNOWN TO BE IDLE.
//
// MEASURED 12-OCT-2026 (status register on every level-0 instruction): idle
// SINTRAN runs a five-instruction loop at 011302-011306 on level 0 with the
// interrupt system AND paging on, every instruction of it. The stand-alone TPE
// monitor runs its work on level 0 with paging OFF (39 million instructions,
// none with paging on; interrupts on for 5% of them). So level 0 with both on is
// SINTRAN doing nothing, and it may sleep after far fewer instructions.
// It is NOT free for every stand-alone program: TPE MEMORY-D04 runs on level 0
// with both on, and its "ADDRESSES IN ADDRESSES" pass took 28.1 s with this rule
// against 8.4 s with --idle-count=0 (MEASURED 12-OCT-2026). With 10000 the host load of an idle SINTRAN was
// 50% of a core, because 10000 instructions take 0.8 ms and the sleep 1.1 ms.
//
// --idle-count=N / [runtime] idle_count = N. 0 turns this off (10000 always).
#define CPU_IDLE_COUNT_DEFAULT 2000u
#define CPU_IDLE_COUNT_PLAIN   10000u
#define CPU_IDLE_COUNT_MAX     60000u
static uint32_t s_idle_count = CPU_IDLE_COUNT_DEFAULT;
static bool     s_idle_count_given = false;   /* set by the command line or the INI file */
static bool     s_idle_count_from_cli = false;

// from_cli: a command-line value wins over a later value from the INI file.
void cpu_idle_set_count(uint32_t count, bool from_cli)
{
    if (!from_cli && s_idle_count_from_cli)
    {
        return;
    }
    if (count > CPU_IDLE_COUNT_MAX)
    {
        count = CPU_IDLE_COUNT_MAX;   // lvlcnt is 16 bits wide
    }
    s_idle_count = count;
    s_idle_count_from_cli = s_idle_count_from_cli || from_cli;
    s_idle_count_given = true;
}

// THE DEFAULT DEPENDS ON WHAT THE MACHINE BOOTS FROM, because that says what will
// run on level 0. The frontend calls this once with the boot type's default
// (set_default_idle_for_boot() in src/frontend/nd100x/nd100x.c):
//
//   a disc (SMD, SCSI, Winchester, CDC) boots an operating system, whose level 0
//       is its idle loop                                        -> CPU_IDLE_COUNT_DISC
//   a floppy, or a program loaded directly (BPUN, BP, a.out, PROG, tape), is
//       normally a stand-alone program that does its work on level 0 - TPE
//       MEMORY-D04 does, with paging and interrupts on, and lost a factor 3.3 to
//       an early sleep (MEASURED 12-OCT-2026)                   -> CPU_IDLE_COUNT_DIRECT
//
// A value from --idle-count or [runtime] idle_count always wins, whichever is
// set first.
void cpu_idle_set_boot_default(uint32_t count)
{
    if (!s_idle_count_given)
    {
        s_idle_count = (count > CPU_IDLE_COUNT_MAX) ? CPU_IDLE_COUNT_MAX : count;
    }
}

// --host-cpu=low|full / [runtime] host_cpu. low (the default) is the sleeping
// above. full never sleeps when the machine is idle: the emulator runs at full
// speed and keeps one host core busy all the time. --throttle is separate and
// still applies.
static bool s_host_cpu_full = false;
static bool s_host_cpu_from_cli = false;

void cpu_idle_set_host_cpu_full(bool full, bool from_cli)
{
    if (!from_cli && s_host_cpu_from_cli)
    {
        return;
    }
    s_host_cpu_full = full;
    s_host_cpu_from_cli = s_host_cpu_from_cli || from_cli;
}

bool cpu_idle_get_host_cpu_full(void)
{
    return s_host_cpu_full;
}

uint32_t cpu_idle_get_count(void)
{
    return s_idle_count;
}

/// @brief CPU tick function - DO NOT CALL THIS DIRECT AS IT NEES setjmp() setup correctly
/// @details This function is called every CPU tick. It fetches the next instruction, executes it, and handles interrupts.
// The --trace line and the BSD kernel-stack high-water mark, both off
// unless asked for; kept out of private_cpu_tick() so the hot path stays short.
static void trace_before_exec(void)
{
    // CPU execution trace to stderr
    if (g_cpu_trace)
    {
        char disasm_str[128];
        disasm_op_to_str(disasm_str, sizeof(disasm_str), ND100_CPU->operand);
        fprintf(
            stderr,
            "%06o %06o %-24s PIL=%d prevPIL=%d A=%06o D=%06o T=%06o X=%06o B=%06o L=%06o P=%06o "
            "STS=%04x PIE=%04x PID=%04x IIE=%04x IID=%04x PGS=%04x MMU=%d INT=%d SEX=%d\n",
            gPC, ND100_CPU->operand, disasm_str, gPIL, (g_reg->reg_STS >> 8) & 0x0F, gA, gD, gT, gX, gB, gL,
            gPC, gSTSr, gPIE, gPID, gIIE, gIID, gPGS, STS_PAGING_ON_IS_SET, STS_INTERRUPT_ON_IS_SET,
            STS_EXTENDED_ADDRESSING_IS_SET);
    }

    // BSD kernel-stack high-water: track deepest kernel frame pointer (B).
    if (g_bsd_debug && gPIL >= 2)
    {
        unsigned short b = gB;
        if (b >= BSD_KSTK_BASE && b < BSD_KSTK_TOP && b < s_bsd_kstk_min)
        {
            s_bsd_kstk_min = b;
            LOG(LOG_CAT_CPU, LOG_INFO, "KSTKHW min=%06o used=%d", s_bsd_kstk_min,
                BSD_KSTK_TOP - s_bsd_kstk_min);
        }
    }
}

static void stop_at_max_instr(void)
{
    LOG(LOG_CAT_CPU, LOG_INFO, "--- CPU stopped: max instruction count reached (%llu) ---",
        (unsigned long long)g_cpu_max_instr);
    cpu_ring_dump();
    cpu_set_run_mode(CPU_SHUTDOWN);
}

/* The instruction limit for a fetch that faults every time: it never reaches the check in
 * private_cpu_tick(), and no instruction is counted. g_instr_counter (the device tick clock) is
 * left as it is; the fetch faults are counted here. A fault that came after the instruction was
 * counted (a data fault, an illegal instruction) moved g_instr_counter and is not one of them. */
static void limit_fetch_faults(void)
{
    Nd100Cpu *const cpu = ND100_CPU;

    if (cpu->instr_counter + 1u != cpu->fault_counter)
    {
        cpu->fault_counter = cpu->instr_counter + 1u;
        cpu->fetch_faults = 0;
        return;
    }
    cpu->fetch_faults++;
    if (g_cpu_max_instr > 0 && cpu->instr_counter + cpu->fetch_faults >= g_cpu_max_instr)
    {
        stop_at_max_instr();
    }
}

static void private_cpu_tick(void)
{
    // Check for level shift (typically after an interrupt or WAIT instruction)
    check_and_switch();

    // Fetch next instruction. The code record (--record-code) does the same fetch and counts
    // it; when it is off this is the one test it costs.
    if (g_rec_code_on)
    {
        g_reg->myreg_PFB = recorder_fetch(gPC);
    }
    else
    {
        g_reg->myreg_PFB = memory_fetch(gPC, false); //TODO: Remove this  step?
    }
    g_reg->myreg_IR = g_reg->myreg_PFB;

    ND100_CPU->operand = g_reg->myreg_IR;


    // Dissasemble ?
    if (g_disasm)
    {
        disasm_instr(gPC, ND100_CPU->operand);
    }

    trace_before_exec();

    // Check max instruction limit
    if (g_cpu_max_instr > 0 && g_instr_counter >= g_cpu_max_instr)
    {
        stop_at_max_instr();
        return;
    }

    // Check breakpoint
    if (g_cpu_breakpoint_enabled && gPC == g_cpu_breakpoint_addr)
    {
        LOG(LOG_CAT_CPU, LOG_WARN, "--- CPU stopped: breakpoint at %06o ---",
            g_cpu_breakpoint_addr);
        cpu_ring_dump();
        cpu_set_run_mode(CPU_SHUTDOWN);
        return;
    }

    if (gPIL > 0)
    {
        ND100_CPU->activate_sleep = true;
    }


    if (ND100_CPU->activate_sleep && !s_host_cpu_full)
    {
        // Check if we need to sleep
        ND100_CPU->lvlcnt = (gPIL == 0) ? (ND100_CPU->lvlcnt + 1) : 0;

        uint32_t idle_after = CPU_IDLE_COUNT_PLAIN;
        if (s_idle_count != 0u && STS_PAGING_ON_IS_SET
            && (gSTSr & (1u << STS_INTERRUPT_ON)) != 0u)
        {
            idle_after = s_idle_count;
        }
        if (ND100_CPU->lvlcnt > idle_after)
        {
#ifndef __EMSCRIPTEN__
            sleep_ms(1); // Sleep 1 ms - skip on WASM to avoid blocking browser
#endif
            ND100_CPU->lvlcnt = 0;
        }
    }

#ifdef WITH_DEBUGGER
    // read once: a debugger that attaches during the instruction sees the next one first
    const bool followed = gDebuggerEnabled;
    const uint16_t followed_pc = gPC;
    const int followed_pil = gPIL;
    // Only a jump, a call or a return can change the call list and the open calls.
    const bool call_or_jump = followed && cpu_calls_concerns(ND100_CPU->operand);
    if (call_or_jump)
    {
        // Debugger need to build the stack-trace to be used for single stepping (step-out)
        s_debugger_hooks->build_stack_trace(gPC, ND100_CPU->operand);
    }
#endif

    // Execute instruction
    g_instr_counter++;
    cpu_do_op(ND100_CPU->operand, false);

#ifdef WITH_DEBUGGER
    // After JPL instruction, we need to update the entry point of the JPL instruction to be able to find the symbol for the stack frame
    if (call_or_jump)
    {
        // The open calls, for step over and step out
        cpu_calls_follow(followed_pc, followed_pil, ND100_CPU->operand);

        // JPL instruction?
        if ((ND100_CPU->operand & 0xF800) == 0134000)
        {
            // We need to update the entry point of the JPL instruction to be able to find the symbol for the stack frame
            s_debugger_hooks->update_jpl_entrypoint(gPC);
        }
    }
#endif
}

/// @brief Helper function for debugger to check if the next instruction is a jump, conditional jump or skp
/// @return true if the next instruction is a jump, jaf, or similar, false otherwise
bool cpu_instruction_is_jump(void)
{
    // The debugger's own read, not the CPU's memory_fetch(): this runs on the debugger thread, and a
    // fault in the CPU's read is a longjmp into the CPU thread's setjmp.
    const int word = Dbg_ReadVirtualMemoryISpace(gPC);
    if (word < 0)
    {
        return false;
    }
    const uint16_t operand = (uint16_t)word;

    // JMP
    if ((operand & 0xF800) == 0124000)
    {
        return true;
    }

    // JPL

    // CJPs - Conditional jumps

    // JAP
    if ((operand & 0xFF00) == 0130000)
    {
        return true;
    }

    // JAN
    if ((operand & 0xFF00) == 0130400)
    {
        return true;
    }

    // JAZ
    if ((operand & 0xFF00) == 0131000)
    {
        return true;
    }

    // JAF
    if ((operand & 0xFF00) == 0131400)
    {
        return true;
    }

    // JPC
    if ((operand & 0xFF00) == 0132000)
    {
        return true;
    }

    // JNC
    if ((operand & 0xFF00) == 0132400)
    {
        return true;
    }

    // JXZ
    if ((operand & 0xFF00) == 0133000)
    {
        return true;
    }

    // JXN
    if ((operand & 0xFF00) == 0133400)
    {
        return true;
    }

    // SKP
    if ((operand & 0xF8C0) == 0140000)
    {
        return true;
    }


    return false;
}

/// @brief run the CPU for a number of ticks.
/// @details This function runs the CPU for a number of ticks. It handles interrupts and checks for level switches.
/* Ring buffer for last N instructions before exit */
#define RING_SIZE CPU_RING_CAPACITY
static CpuRingEntry ring_buf[RING_SIZE];
static int ring_idx = 0;
/* How many ring slots hold a recorded instruction (up to RING_SIZE), so a
 * snapshot never hands out empty slots as instructions. */
static int ring_count = 0;

/* Recording for the debugger (DAP setCpuTracing), separate from the exit dump
 * so a debugger can read the ring without asking for a dump at exit. The ring
 * records when either this or g_cpu_ring_dump_size is on. */
static bool s_ring_trace_enabled = false;
static bool s_ring_pc_filter_on = false;
static uint16_t s_ring_pc_filter = 0;

static void ring_record(unsigned short pc, unsigned char pil, unsigned short opcode)
{
    if (g_cpu_ring_dump_size <= 0 && !(CPU_DEBUGGER_HERE && s_ring_trace_enabled))
    {
        return;
    }
    /* A PC filter keeps only the instructions fetched at that one address. */
    if (s_ring_pc_filter_on && pc != s_ring_pc_filter)
    {
        return;
    }
    ring_buf[ring_idx].pc = pc;
    ring_buf[ring_idx].pil = pil;
    ring_buf[ring_idx].opcode = opcode;
    ring_buf[ring_idx].a_reg = gA;
    ring_buf[ring_idx].sts = gSTSr;
    ring_buf[ring_idx].pid = gPID;
    ring_buf[ring_idx].pie = gPIE;
    ring_buf[ring_idx].iid = gIID;
    ring_buf[ring_idx].iie = gIIE;
    ring_buf[ring_idx].devbits = ND100_CPU->last_device_irq_bits;
    ring_idx = (ring_idx + 1) % RING_SIZE;
    if (ring_count < RING_SIZE)
    {
        ring_count++;
    }
}

void cpu_ring_set_tracing(bool enabled, bool pc_filter_on, uint16_t pc_filter)
{
    s_ring_trace_enabled = enabled;
    s_ring_pc_filter_on = pc_filter_on;
    s_ring_pc_filter = pc_filter;
}

bool cpu_ring_tracing_enabled(void)
{
    return CPU_DEBUGGER_HERE && s_ring_trace_enabled;
}

bool cpu_ring_pc_filter(uint16_t *pc_filter)
{
    if (s_ring_pc_filter_on && pc_filter)
    {
        *pc_filter = s_ring_pc_filter;
    }
    return s_ring_pc_filter_on;
}

int cpu_ring_snapshot(CpuRingEntry *out, int max_entries)
{
    if (!out || max_entries <= 0)
    {
        return 0;
    }
    int count = ring_count < max_entries ? ring_count : max_entries;
    /* The most recent `count` entries, oldest first, as cpu_ring_dump walks. */
    for (int i = 0; i < count; i++)
    {
        out[i] = ring_buf[(ring_idx - count + i + RING_SIZE) % RING_SIZE];
    }
    return count;
}

void cpu_ring_dump(void)
{
    int i;
    char disasm_str[128];
    char line[256];
    int at;

    if (g_cpu_ring_dump_size <= 0)
    {
        return;
    }

    int count = g_cpu_ring_dump_size;
    if (count > RING_SIZE)
    {
        count = RING_SIZE;
    }

    LOG(LOG_CAT_CPU, LOG_INFO, "--- CPU state at exit ---");
    LOG(LOG_CAT_CPU, LOG_INFO, "PIL=%d PC=%06o A=%06o D=%06o T=%06o X=%06o B=%06o L=%06o", gPIL,
        gPC, gA, gD, gT, gX, gB, gL);
    LOG(LOG_CAT_CPU, LOG_INFO, "STS=%04x PID=%04x PIE=%04x IID=%04x IIE=%04x PVL=%d", gSTSr, gPID,
        gPIE, gIID, gIIE, gPVL);

    /* The two per-level rows and every ring row are single lines built from
     * many fragments, so each is assembled in full before it is logged. */
    at = line_append(line, sizeof(line), 0, "STS per-level: ");
    for (i = 0; i < 16; i++)
    {
        at = line_append(line, sizeof(line), at, "[%d]=%03o ", i, g_reg->reg[i][0] & 0xFF);
    }
    LOG(LOG_CAT_CPU, LOG_INFO, "%s", line);

    at = line_append(line, sizeof(line), 0, "PC per-level:  ");
    for (i = 0; i < 16; i++)
    {
        at = line_append(line, sizeof(line), at, "[%d]=%06o ", i, g_reg->reg[i][_P]);
    }
    LOG(LOG_CAT_CPU, LOG_INFO, "%s", line);

    LOG(LOG_CAT_CPU, LOG_INFO, "--- Last %d instructions before exit ---", count);
    LOG(LOG_CAT_CPU, LOG_INFO,
        "  [  ] PIL    PC   OPCODE  DISASM                    A    STS   PID   PIE   "
        "IID   IIE  DEVBITS");
    /* Walk the ring from (ring_idx - count) to (ring_idx - 1), oldest first */
    for (i = 0; i < count; i++)
    {
        int idx = (ring_idx - count + i + RING_SIZE) % RING_SIZE;
        if (ring_buf[idx].pc || ring_buf[idx].pil)
        {
            disasm_op_to_str(disasm_str, sizeof(disasm_str), ring_buf[idx].opcode);
            LOG(LOG_CAT_CPU, LOG_INFO,
                "  [%3d] %2d %06o %06o %-24s %06o %04x %04x %04x %04x %04x %04x", i,
                ring_buf[idx].pil, ring_buf[idx].pc, ring_buf[idx].opcode, disasm_str,
                ring_buf[idx].a_reg, ring_buf[idx].sts, ring_buf[idx].pid, ring_buf[idx].pie,
                ring_buf[idx].iid, ring_buf[idx].iie, ring_buf[idx].devbits);
        }
    }
}

/// @param ticks_arg Number of ticks to run the CPU. Use -1 for infinite.
/// @return Returns the number of ticks left to run.

int cpu_run(int ticks_arg)
{
    /* volatile: a fault longjmp()s back to the setjmp() below, and C11 7.13.2.1
     * leaves a non-volatile local that changed since setjmp indeterminate. */
    volatile int ticks = ticks_arg;
#ifdef WITH_DEBUGGER
    if (cpu_get_debugger_control_granted())
    {
#ifndef __EMSCRIPTEN__
        // One millisecond, as machine_run() waits: the debugger holds the CPU for one request, which
        // takes well under that, and after 100 ms here the program stood still long after it.
        sleep_ms(1); // Portable (POSIX nanosleep / Windows Sleep)
#endif
        return ticks; // Debugger has control, return immediately
    }
#endif

    // Set up longjmp target once at startup
    if (setjmp(ND100_CPU->trap) != 0)
    {
        // We had an interrupt (MPV, PF, or illegal instruction)
        // PGS bit 15 indicates if fault was during fetch (1) or data cycle (0)

        // PGS:
        //
        // if bit 15 is a one, the page fault or protection violation occurred during the fetch of an instruction.
        // In this case, the P register has not been incremented and the instruction causing the violation(and the restart point)
        //
        // If bit 15 is zero, the page fault or protection violation occurred during the data cycles of an instruction.
        // In this case, the P register points to the instruction after the instruction causing the internal hardware status interrupt.
        // When the cause of the internal hardware status interrupt has been removed, the restart point will be found by subtracting one from the P register.

        if (g_cpu_trace)
        {
            LOG(LOG_CAT_CPU, LOG_INFO, "*** FAULT RETURN PC=%06o PGS=%04x PEA=%06o PIL=%d MMU=%d",
                gPC, gPGS, gPEA, gPIL, STS_PAGING_ON_IS_SET);
        }
        if (ND100X_HOT_TRACE && Log_IsEnabled(LOG_CAT_TRAP, LOG_TRACE))
        {
            log_write(LOG_CAT_TRAP, LOG_TRACE, "CPU: Interrupt handler returned, PC=%06o, PGS=%04x",
                      gPC, gPGS);
        }

        /* A faulted instruction uses its tick: the longjmp came past the count at the end of the
         * loop, so without this a program whose every instruction faults would keep the CPU here
         * for good and its caller (a stop request, the keyboard, the screens) would never run. */
        limit_fetch_faults();
        if (ticks > 0)
        {
            ticks--;
            if (ticks == 0)
            {
                check_and_switch(); // as the next tick would do first: a level change is made now
            }
        }
    }


    while (ticks != 0)
    {
        CPURunMode current_run_mode = cpu_get_run_mode();

#ifdef WITH_DEBUGGER
// Async pause is human-latency, so poll it on the emulated machine's own
// timebase rather than per instruction or host wall-clock. 10550 instr is
// one ~20ms RTC period (device_rtc.c TICKS_20MS); 10 periods ~= 200ms of
// emulated time. Running faster than real-time only shortens the wall-clock
// latency, never lengthens it, so this is robust to any throttle/"max" speed.
//
// This MUST live at the top of the loop, before private_cpu_tick(): a page
// fault / protection violation longjmp()s back to the setjmp() target above
// and re-enters the loop here, skipping the tail. A tight trap-14 page-fault
// loop faults on every tick, so a tail-of-loop poll would never be reached
// and pause would hang until it times out. Polling here is fault-loop-proof.
#define DBG_POLL_INSTR (10550 * 10)
        if (gDebuggerEnabled && ++ND100_CPU->debugger_poll >= DBG_POLL_INSTR)
        {
            ND100_CPU->debugger_poll = 0;
            if (cpu_get_debugger_request_pause())
            {
                // return ASAP, let the caller handle the debugger request
                return ticks;
            }
        }
#endif


        if (current_run_mode == CPU_RUNNING) // Including Normal and Paused (=debugger mode)
        {
            {
                uint16_t pre_pc = gPC;
                uint16_t pre_pil = gPIL;
                /* ND100X_GUEST_MON_TRACE: the answer, when the level-1 program that gave a MON runs
                 * again (cpu_guest_mon_debug.c); the test here keeps the call off the common path */
                if (g_guest_mon_pending > 0)
                {
                    cpu_guest_mon_trace_return(pre_pc, pre_pil);
                }
                private_cpu_tick();
                ring_record(pre_pc, pre_pil, ND100_CPU->operand);
            }

#ifndef ND100X_CPU_LOCAL /* a CPU of the local form has no devices */
            // Tick IO devices pr cpu tick
            IO_Tick();
#endif

            // A level change asked for by this instruction or by a device interrupt takes
            // effect between this instruction and the next. Making it here, and not only at
            // the start of the next tick, puts the P register of the level that runs next
            // into gPC before the breakpoint check below: the first instruction a level
            // runs after a switch is checked like every other one. Without this, a
            // breakpoint on the first instruction a level runs when it is entered (a
            // SINTRAN program entered from the monitor) was never hit. The check at the top
            // of private_cpu_tick() stays for the first tick of a run and for the tick
            // after a page fault (longjmp to the setjmp above); it does nothing when no
            // change is pending (gCHKIT clear).
            check_and_switch();

            // CPU throttle: sleep if running ahead of target speed
            if (cpu_throttle_enabled)
            {
#define THROTTLE_CHECK_INTERVAL 10550 // Check every RTC period

                if (ND100_CPU->throttle_start_ns == 0)
                {
                    ND100_CPU->throttle_start_ns = throttle_get_ns();
                }
                ND100_CPU->throttle_instr_count++;

                if (ND100_CPU->throttle_instr_count >= THROTTLE_CHECK_INTERVAL)
                {
                    uint64_t now_ns = throttle_get_ns();
                    uint64_t elapsed_ns = now_ns - ND100_CPU->throttle_start_ns;
                    // Target: THROTTLE_CHECK_INTERVAL instructions at cpu_throttle_mhz MHz
                    uint64_t target_ns =
                        (uint64_t)(THROTTLE_CHECK_INTERVAL * 1000.0 / cpu_throttle_mhz);

                    if (elapsed_ns < target_ns)
                    {
                        uint64_t sleep_ns = target_ns - elapsed_ns;
                        if (sleep_ns > 1000000)
                        { // > 1ms: use sleep
                            sleep_ms((unsigned int)(sleep_ns / 1000000));
                        }
                        // Spin-wait remainder for precision
                        while (throttle_get_ns() - ND100_CPU->throttle_start_ns < target_ns)
                        {
                            // spin
                        }
                    }
                    ND100_CPU->throttle_start_ns = throttle_get_ns();
                    ND100_CPU->throttle_instr_count = 0;
                }
            }

            if (ticks > 0)
            {
                ticks--;
            }

#ifdef WITH_DEBUGGER
            // PC-breakpoint check, gated like watchpoints: when nothing is armed
            // this is one compare; the hash walk in check_for_breakpoint() only
            // runs when gPC actually has a breakpoint (or a single-step is pending).
            if (gDebuggerEnabled &&
                (g_breakpoint_step_pending || (g_breakpoint_entry_count > 0 &&
                                               (g_breakpoint_bitmap[gPC >> 3] & (1 << (gPC & 7))))))
            {
                if (bkpt_check_hit() != STOP_REASON_NONE)
                {
                    return ticks;
                }
            }
#endif
        }

        else if (current_run_mode == CPU_STOPPED)
        {
            LOG(LOG_CAT_CPU, LOG_INFO, "CPU: WAS STOPPED, SHUTTING DOWN");
            cpu_ring_dump();
            cpu_set_run_mode(CPU_SHUTDOWN);
            break;
        }
        else
        {
            break; // Exit loop if we are in any other state.
        }
    }

    return ticks;
}


/*
 * Selects the emulated CPU model from the ND100X_CPUTYPE environment variable.
 *
 * Accepted (case sensitive, matching the CpuType enum spelling):
 *   ND100, ND100CE, ND100CX, ND110, ND110CE, ND110CX, ND110PCX
 *
 * Unset or unrecognised leaves the compiled-in default (ND110CX) untouched.  This exists
 * so a machine's SINTRAN-/TPE-visible identity can be changed without a rebuild; it is
 * read once, from cpu_init(), BEFORE Setup_Instructions() builds the dispatch table.
 */
void cpu_set_type_from_env(void)
{
    const char *name = getenv("ND100X_CPUTYPE");

    if (name == NULL)
    {
        return;
    }

    if (strcmp(name, "ND100") == 0)
    {
        g_current_cpu_type = ND100;
    }
    else if (strcmp(name, "ND100CE") == 0)
    {
        g_current_cpu_type = ND100CE;
    }
    else if (strcmp(name, "ND100CX") == 0)
    {
        g_current_cpu_type = ND100CX;
    }
    else if (strcmp(name, "ND110") == 0)
    {
        g_current_cpu_type = ND110;
    }
    else if (strcmp(name, "ND110CE") == 0)
    {
        g_current_cpu_type = ND110CE;
    }
    else if (strcmp(name, "ND110CX") == 0)
    {
        g_current_cpu_type = ND110CX;
    }
    else if (strcmp(name, "ND110PCX") == 0)
    {
        g_current_cpu_type = ND110PCX;
    }
    else
    {
        LOG(LOG_CAT_CPU, LOG_WARN, "Unknown ND100X_CPUTYPE '%s' - keeping the default", name);
    }
}

/* Memory to zero: the words that are installed, and those that were at the last clearing. Nothing
 * reaches a word above the installed size (cpu_mms.c checks every access). */
static void clear_memory(void)
{
    const uint32_t words =
        g_nd_memsize > ND100_CPU->memory_words ? g_nd_memsize : ND100_CPU->memory_words;
    memset(g_volatile_memory.n_Array, 0, (size_t)words * sizeof(uint16_t));
    ND100_CPU->memory_words = g_nd_memsize;
}

/* The CPU the calling thread works with, as a fresh start leaves it. */
static void init_one(void)
{
    memset(g_reg, 0, sizeof(struct CpuRegs)); /* an empty register set */
    ND100_CPU->is_set_up = true;

    clear_memory();

    cpu_setbit_sts_msb(STS_ND100_INDICATOR, 1);
    gCSR = 1 << 2; /* this bit sets the cache as not available */

    /* Set cpu as running for now. Probably should depend on settings */
    cpu_set_run_mode(CPU_RUNNING);
    g_instr_counter = 0;
    if (ND100_CPU->shell_state)
    {
        ND100_CPU->shell_state->on_reset(ND100_CPU->shell_state); /* its instruction count starts again too */
    }

    // Allocate ShadowMemory for pagetables
    mms_create_paging_tables();

    // Register the physical memory banks. Installed local RAM becomes an
    // ND_MEM_LOCAL bank sized from g_nd_memsize, which the frontend has already
    // set from --memory / the .ini memory= key. Shared MPM-5 windows are
    // registered later, by whoever attaches an ND-5000. Done here and NOT in
    // cpu_reset(): the banks are machine wiring, not CPU state, and a reset must
    // not unplug memory that is still physically present.
    mms_memory_banks_init();

    gALD = 01560; // oct 1560 (ALD position 4, Binary load from 1560) // Floppy
}

void cpu_init_shared(void)
{
    /* Pick the CPU model BEFORE the dispatch table is built - it gates whole groups. */
    cpu_set_type_from_env();

    /*
     * The VERSN identity (back-wiring PROM + microprogram/print version) depends on
     * the CPU model, so it is reset AFTER cpu_set_type_from_env() and then given the
     * chance to be overridden by the ND100X_* identity variables. See opcode_versn_read_cpu_version().
     */
    cpu_versn_reset();
    cpu_versn_set_identity_from_env();
    cpu_guest_dump_from_env();

    /* OK lets set up the parsing for our current cpu before we start it. */
    cpu_instructions();
}

void cpu_init(bool debugger_enabled, int debugger_port)
{
    init_one();
    cpu_init_shared();

    g_reg->debugger_enabled = debugger_enabled;
    gDebuggerPort = debugger_port;

    if (g_disasm)
    {
        disasm_setlbl(gPC);
    }
}

/* CPUs of cpu_new(). */
static int s_cpu_count;

int cpu_count(void)
{
    return __atomic_load_n(&s_cpu_count, __ATOMIC_ACQUIRE);
}

Nd100Cpu *cpu_new(char *why, size_t whyn)
{
#ifdef ND100X_CPU_LOCAL
    Nd100Cpu *const cpu = calloc(1, sizeof *cpu);
    Ndram *const memory = calloc(g_nd_memsize, sizeof(uint16_t));
    if (cpu == NULL || memory == NULL)
    {
        free(cpu);
        free(memory);
        snprintf(why, whyn, "no memory for an ND-100 CPU with %u words", (unsigned)g_nd_memsize);
        return NULL;
    }
    (void)__atomic_fetch_add(&s_cpu_count, 1, __ATOMIC_ACQ_REL);
    cpu->memory = memory;
    cpu->memory_words = g_nd_memsize;
    Nd100Cpu *const before = cpu_bind(cpu);
    init_one();
    cpu_set_run_mode(CPU_SHUTDOWN);
    const bool paging = g_paging_tables.isInitialized != 0;
    (void)cpu_bind(before);
    if (!paging)
    {
        cpu_free(cpu);
        snprintf(why, whyn, "no memory for the page tables of an ND-100 CPU");
        return NULL;
    }
    return cpu;
#else
    int none = 0;
    if (!__atomic_compare_exchange_n(&s_cpu_count, &none, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
    {
        snprintf(why, whyn, "this nd100x has one ND-100 CPU in a process (it was built without "
                            "ND100X_CPU_LOCAL), and it is in use");
        return NULL;
    }
    return &g_nd100_cpu;
#endif
}

void cpu_free(Nd100Cpu *cpu)
{
    if (cpu == NULL)
    {
        return;
    }
#ifdef ND100X_CPU_LOCAL
    Nd100Cpu *const before = cpu_bind(cpu);
    mms_destroy_paging_tables();
    (void)cpu_bind(before);
    free(cpu->ecc_latch);
    if (cpu->shell_state)
    {
        cpu->shell_state->free_state(cpu->shell_state); /* the shell's, freed by the shell */
    }
    free(cpu->memory);
    free(cpu);
#endif
    (void)__atomic_fetch_sub(&s_cpu_count, 1, __ATOMIC_ACQ_REL);
}

/// @brief Initialize the CPU debugger
/// @details This function initializes the CPU debugger thread

/// @return 0, or -1 when the debugger is enabled and no debugger was installed
///         (debugger_install, src/debugger/debugger.c)
int cpu_init_debugger(void)
{
#ifdef WITH_DEBUGGER
    if (!gDebuggerEnabled)
    {
        return 0;
    }
    if (s_debugger_hooks == NULL)
    {
        return -1;
    }
    bkpt_manager_init();
    s_debugger_hooks->start();
#endif
    return 0;
}

/// @brief Reset the CPU
/// @details This function resets the CPU registers and memory. It also destroys the paging tables and recreates them.
void cpu_reset(void)
{
    clear_memory();
    cpu_reset_keep_memory();
}

/* cpu_reset() without clearing memory: registers 0, paging off, new empty page tables, the memory
 * as it is. For a program started on a terminal's memory (nd100_run_load): lane 2 kept the words the
 * programs before left (nd-lang probes FL1/RD1, docs/measurements/test-system-layout-2026-12-13.md). */
void cpu_reset_keep_memory(void)
{

    // Reset registers (preserve debugger state across reset)
#ifdef WITH_DEBUGGER
    // Everything but debugger_enabled. It is not cleared and put back: a restart asked for by the debug
    // client makes this reset on the debugger thread, and the waiting CPU thread reads the flag.
    const size_t kept = offsetof(struct CpuRegs, debugger_enabled);
    const size_t after = kept + sizeof(g_reg->debugger_enabled);
    memset(g_reg, 0, kept);
    memset((char *)g_reg + after, 0, sizeof(struct CpuRegs) - after);
#else
    memset(g_reg, 0, sizeof(struct CpuRegs));
#endif
#ifdef WITH_DEBUGGER
    if (gDebuggerEnabled)
    {
        cpu_calls_reset(true); /* nothing has been called yet */
    }
#endif

    cpu_setbit_sts_msb(STS_ND100_INDICATOR, 1);
    gCSR = 1 << 2; /* this bit sets the cache as not available */

    // Destroy paging tables (they will be recreated when cpu is initialized)
    mms_destroy_paging_tables();

    // Allocate ShadowMemory for pagetables
    mms_create_paging_tables();


    cpu_set_run_mode(CPU_RUNNING);
    g_instr_counter = 0;
    if (ND100_CPU->shell_state)
    {
        ND100_CPU->shell_state->on_reset(ND100_CPU->shell_state); /* its instruction count starts again too */
    }
}

/// @brief Cleanup the CPU
/// @details This function cleans up the CPU. It destroys the paging tables and stops the debugger thread.
void cpu_cleanup(void)
{
    // Destroy paging tables
    mms_destroy_paging_tables();

#ifdef WITH_DEBUGGER
    if (gDebuggerEnabled && s_debugger_hooks)
    {
        s_debugger_hooks->stop_thread();
    }
#endif
}


/// @brief Request from the debugger to take control of the CPU
/// @param requested
void cpu_set_debugger_request_pause(bool requested)
{
#ifdef WITH_DEBUGGER
    if (requested)
    {
        (void)nd_atomic_change(&ND100_CPU->debugger_turn, DEBUGGER_TURN_NONE, DEBUGGER_TURN_ASKED);
    }
    else
    {
        nd_atomic_store(&ND100_CPU->debugger_turn, DEBUGGER_TURN_NONE); /* also a grant ends */
    }
#else
    (void)requested;
#endif
}

/// @brief Check if the debugger has requested to pause the CPU
/// @return true if the debugger has requested to pause the CPU, false otherwise
/// @details This function is used to check if the debugger has requested to pause the CPU.
bool cpu_get_debugger_request_pause(void)
{
#ifdef WITH_DEBUGGER
    return nd_atomic_load(&ND100_CPU->debugger_turn) != DEBUGGER_TURN_NONE;
#else
    return false;
#endif
}

/// @brief Set the debugger control granted flag
/// @param requested
/// @details This function is used to set the debugger control granted flag.
void cpu_set_debugger_control_granted(bool requested)
{
#ifdef WITH_DEBUGGER
    /* a grant only for a request that still stands */
    (void)nd_atomic_change(&ND100_CPU->debugger_turn,
                           requested ? DEBUGGER_TURN_ASKED : DEBUGGER_TURN_GRANTED,
                           requested ? DEBUGGER_TURN_GRANTED : DEBUGGER_TURN_NONE);
#else
    (void)requested;
#endif
}

/// @brief Check if the debugger control is granted
/// @details This function is used to check if the debugger control is granted.
/// @return  true if the debugger control is granted, false otherwise
bool cpu_get_debugger_control_granted(void)
{
#ifdef WITH_DEBUGGER
    return nd_atomic_load(&ND100_CPU->debugger_turn) == DEBUGGER_TURN_GRANTED;
#else
    return false;
#endif
}

void cpu_debugger_wait_begin(void)
{
#ifdef WITH_DEBUGGER
    nd_atomic_store_bool(&ND100_CPU->debugger_in_wait, true);
#endif
}

void cpu_debugger_wait_end(const volatile int *stop_flag)
{
#ifdef WITH_DEBUGGER
    /* The debugger asks for the pause and then looks at the mark; here the mark goes first and the
     * request is looked at after it. One of the two always sees the other. */
    nd_atomic_store_bool(&ND100_CPU->debugger_in_wait, false);
    while (cpu_get_debugger_request_pause() && cpu_get_run_mode() != CPU_SHUTDOWN &&
           !(stop_flag && __atomic_load_n(stop_flag, __ATOMIC_ACQUIRE)))
    {
        nd_atomic_store_bool(&ND100_CPU->debugger_in_wait, true);
#ifndef __EMSCRIPTEN__
        sleep_ms(1);
#endif
        nd_atomic_store_bool(&ND100_CPU->debugger_in_wait, false);
    }
#else
    (void)stop_flag;
#endif
}

void cpu_set_start_held(bool held)
{
#ifdef WITH_DEBUGGER
    nd_atomic_store_bool(&ND100_CPU->start_held, held);
#else
    (void)held;
#endif
}

bool cpu_start_is_held(void)
{
#ifdef WITH_DEBUGGER
    return nd_atomic_load_bool(&ND100_CPU->start_held);
#else
    return false;
#endif
}

bool cpu_debugger_in_wait(void)
{
#ifdef WITH_DEBUGGER
    return nd_atomic_load_bool(&ND100_CPU->debugger_in_wait);
#else
    return false;
#endif
}

/// @brief Set the debugger stop reason
/// @param reason The reason for stopping the cpu
void cpu_set_stop_reason(CpuStopReason reason)
{
#ifdef WITH_DEBUGGER
    nd_atomic_store(&ND100_CPU->stop_reason, (int)reason);
#else
    (void)reason;
#endif
}


CpuStopReason cpu_get_stop_reason(void)
{
#ifdef WITH_DEBUGGER
    return (CpuStopReason)nd_atomic_load(&ND100_CPU->stop_reason);
#else
    return STOP_REASON_NONE;
#endif
}


void cpu_set_run_mode(CPURunMode new_mode)
{
#ifdef WITH_DEBUGGER
    nd_atomic_store(&ND100_CPU->run_mode, (int)new_mode);
#else
    ND100_CPU->run_mode_plain = new_mode;
#endif
}


CPURunMode cpu_get_run_mode(void)
{
#ifdef WITH_DEBUGGER
    return (CPURunMode)nd_atomic_load(&ND100_CPU->run_mode);
#else
    return (CPURunMode)ND100_CPU->run_mode_plain;
#endif
}

// CPU throttle API
void cpu_throttle_set_enabled(bool enabled)
{
    cpu_throttle_enabled = enabled;
    if (enabled)
    {
        LOG(LOG_CAT_CPU, LOG_INFO, "CPU throttle: ON (%.2f MHz)", cpu_throttle_mhz);
    }
    else
    {
        LOG(LOG_CAT_CPU, LOG_INFO, "CPU throttle: OFF (full speed)");
    }
}

bool cpu_throttle_get_enabled(void)
{
    return cpu_throttle_enabled;
}

void cpu_throttle_set_mhz(double mhz)
{
    if (mhz < 0.1)
    {
        mhz = 0.1;
    }
    if (mhz > 100.0)
    {
        mhz = 100.0;
    }
    cpu_throttle_mhz = mhz;
    LOG(LOG_CAT_CPU, LOG_INFO, "CPU throttle: target %.3f MHz", cpu_throttle_mhz);
}

double cpu_throttle_get_mhz(void)
{
    return cpu_throttle_mhz;
}
