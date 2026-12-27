/*
 * nd100_dump.c - the CPU's part of the dump of a program that a fault ended (nd100_dump.h).
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * Memory and tables are read by the debugger's reads, which raise no trap and set no page bit
 * (Dbg_ReadPhysicalMemory, mms_get_page_table_entry).
 */
#include "nd100_dump.h"

#include <stdio.h>
#include <stdlib.h>

#include "cpu_types.h"
#include "cpu_protos.h"

/* The version and the commit the VERS block names, written on every build by cmake/git_stamp.cmake
 * (src/ndmon/CMakeLists.txt, nd100_dump_stamp); "unknown" in it when git cannot say. */
#include "nd100x_version.h"
#define ND100X_DUMP_VERSION ND100X_VERSION
#define ND100X_DUMP_COMMIT ND100X_GIT_DESCRIBE

#define PAGE_WORDS 1024u
#define TABLE_PAGES 64u
#define LAST_MAX 256

/* Whether the current level works with 16 page tables (PCR bit 2, MMS2 only), else with 4: the
 * two forms lie differently in the shadow memory (dbg_map_virtual_to_physical, cpu_mms.c). */
static bool sixteen_tables(void)
{
    return g_mms_type == MMS2 && (g_reg->reg_PCR[gPIL] & (1u << 2)) != 0;
}

/* The entry of a page table, 0 when the table is not there. */
static uint32_t table_entry(unsigned table, unsigned page)
{
    const bool sixteen = sixteen_tables();
    if (!g_paging_tables.isInitialized || table >= (sixteen ? 16u : 4u))
    {
        return 0;
    }
    return mms_get_page_table_entry(table, page, sixteen ? Sixteen : Four);
}

/* Word address of the physical page an entry names, or -1 when the entry gives no access. */
static int64_t entry_page(uint32_t entry)
{
    if ((entry & (7u << 29)) == 0)
    {
        return -1;
    }
    return (int64_t)(entry & (STS_EXTENDED_ADDRESSING_IS_SET ? 0x3FFFu : 0x1FFu)) * PAGE_WORDS;
}

/* One page of 1024 words, high byte first. */
static int one_page(MonDump *d, char space, unsigned page, int64_t physical)
{
    uint8_t data[PAGE_WORDS * 2u];
    for (unsigned i = 0; i < PAGE_WORDS; i++)
    {
        const int w = Dbg_ReadPhysicalMemory((uint32_t)physical + i);
        if (w < 0)
        {
            return 0; /* not memory */
        }
        data[2u * i] = (uint8_t)((unsigned)w >> 8);
        data[2u * i + 1u] = (uint8_t)w;
    }
    return mon_dump_page(d, space, page, (uint32_t)(physical / PAGE_WORDS), data);
}

static char table_letter(unsigned table)
{
    return "0123456789ABCDEF"[table & 15u];
}

/* Memory: with paging on, space '0'..'F' is a page table; off, space 'R' is the first 64K words
 * of physical memory. First the pages of the current level's own two tables round P, B and X. */
static void memory(MonDump *d, uint16_t at)
{
    mon_dump_memory(d, PAGE_WORDS * 2u);
    if (!STS_PAGING_ON_IS_SET)
    {
        for (unsigned p = 0; p < TABLE_PAGES; p++)
        {
            if (one_page(d, 'R', p, (int64_t)p * PAGE_WORDS) != 0)
            {
                return;
            }
        }
        return;
    }
    const uint16_t first[4] = {at, gB, gX, gPC};
    for (unsigned k = 0; k < 4u; k++)
    {
        for (unsigned table = 0; table < 16u; table++)
        {
            const unsigned page = first[k] >> 10;
            const int64_t physical = entry_page(table_entry(table, page));
            if (physical >= 0 && one_page(d, table_letter(table), page, physical) != 0)
            {
                return;
            }
        }
    }
    for (unsigned table = 0; table < 16u; table++)
    {
        for (unsigned page = 0; page < TABLE_PAGES; page++)
        {
            const int64_t physical = entry_page(table_entry(table, page));
            if (physical >= 0 && one_page(d, table_letter(table), page, physical) != 0)
            {
                return;
            }
        }
    }
}

/* MAP: 8 bytes an entry: letter, number, 2 bytes, 4 bytes, high byte first. 'F', the first: the
 * paging system (1 or 2; whether paging is on is in STS). 'C': the paging control register of a
 * level. 'T': a page table entry that is not 0 (table, page, the 32-bit entry). */
static void map_put(uint8_t *out, char kind, unsigned number, unsigned page, uint32_t value)
{
    out[0] = (uint8_t)kind;
    out[1] = (uint8_t)number;
    out[2] = (uint8_t)(page >> 8);
    out[3] = (uint8_t)page;
    out[4] = (uint8_t)(value >> 24);
    out[5] = (uint8_t)(value >> 16);
    out[6] = (uint8_t)(value >> 8);
    out[7] = (uint8_t)value;
}

static void tables(MonDump *d)
{
    uint8_t *const out = (uint8_t *)malloc((1u + 16u + 16u * TABLE_PAGES) * 8u);
    size_t n = 0;
    if (!out)
    {
        mon_dump_not_made(d, "MAP ", "no memory for it");
        return;
    }
    map_put(&out[n], 'F', 0, 0, g_mms_type == MMS2 ? 2u : 1u);
    n += 8u;
    for (unsigned level = 0; level < 16u; level++)
    {
        map_put(&out[n], 'C', level, 0, g_reg->reg_PCR[level]);
        n += 8u;
    }
    for (unsigned table = 0; table < 16u; table++)
    {
        for (unsigned page = 0; page < TABLE_PAGES; page++)
        {
            const uint32_t e = table_entry(table, page);
            if (e != 0)
            {
                map_put(&out[n], 'T', table, page, e);
                n += 8u;
            }
        }
    }
    (void)mon_dump_binary(d, "MAP ", ND100_DUMP_MAP_VERSION, out, n);
    free(out);
}

static void registers(MonDump *d, uint16_t at)
{
    static const struct
    {
        const char *name;
        int index;
    } names[] = {{"STS", _STS}, {"D", _D},   {"P", _P},   {"B", _B},   {"L", _L},   {"A", _A},
                 {"T", _T},     {"X", _X},   {"U0", _U0}, {"U1", _U1}, {"U2", _U2}, {"U3", _U3},
                 {"U4", _U4},   {"U5", _U5}, {"U6", _U6}, {"U7", _U7}};
    char name[24];
    mon_dump_register(d, "P", at, true);
    mon_dump_register(d, "A", gA, true);
    mon_dump_register(d, "D", gD, true);
    mon_dump_register(d, "T", gT, true);
    mon_dump_register(d, "X", gX, true);
    mon_dump_register(d, "B", gB, true);
    mon_dump_register(d, "L", gL, true);
    mon_dump_register(d, "STS", gSTSr, true);
    mon_dump_register(d, "PIL", gPIL, true);
    mon_dump_register(d, "PCR", g_reg->reg_PCR[gPIL], true);
    for (unsigned level = 0; level < 16u; level++)
    {
        for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        {
            (void)snprintf(name, sizeof name, "%s.%u", names[i].name, level);
            mon_dump_register(d, name, g_reg->reg[level][names[i].index], false);
        }
        (void)snprintf(name, sizeof name, "PCR.%u", level);
        mon_dump_register(d, name, g_reg->reg_PCR[level], false);
    }
    mon_dump_register(d, "PGS", g_reg->reg_PGS, false);
    mon_dump_register(d, "PVL", g_reg->reg_PVL, false);
    mon_dump_register(d, "IIC", g_reg->reg_IIC, false);
    mon_dump_register(d, "IID", g_reg->reg_IID, false);
    mon_dump_register(d, "IIE", g_reg->reg_IIE, false);
    mon_dump_register(d, "PID", g_reg->reg_PID, false);
    mon_dump_register(d, "PIE", g_reg->reg_PIE, false);
    mon_dump_register(d, "PES", g_reg->reg_PES, false);
    mon_dump_register(d, "PEA", g_reg->reg_PEA, false);
    /* the rest of what a debugger shows */
    mon_dump_register(d, "PANS", g_reg->reg_PANS, false);
    mon_dump_register(d, "PANC", g_reg->reg_PANC, false);
    mon_dump_register(d, "OPR", g_reg->reg_OPR, false);
    mon_dump_register(d, "LMP", g_reg->reg_LMP, false);
    mon_dump_register(d, "CSR", g_reg->reg_CSR, false);
    mon_dump_register(d, "ALD", g_reg->reg_ALD, false);
    mon_dump_register(d, "PGC", g_reg->reg_PGC, false);
    mon_dump_register(d, "CCL", g_reg->reg_CCL, false);
    mon_dump_register(d, "LCIL", g_reg->reg_LCIL, false);
    mon_dump_register(d, "UCIL", g_reg->reg_UCIL, false);
    mon_dump_register(d, "ECCR", g_reg->reg_ECCR, false);
    mon_dump_register(d, "EA", gEA, false);
}

/* The instruction word at P, by the program's instruction space. */
static void instruction(MonDump *d, uint16_t at)
{
    char text[128] = "";
    const int w = Dbg_ReadVirtualMemoryISpace_PIL(at, -1);
    if (w < 0)
    {
        mon_dump_say(d, MON_DUMP_INSTRUCTION, "there is no memory at that address");
        return;
    }
    disasm_op_to_str(text, sizeof text, (uint16_t)w);
    mon_dump_say(d, MON_DUMP_INSTRUCTION, "%06oB  %06oB  %s", (unsigned)at, (unsigned)w, text);
    mon_dump_set(d, "STOP", "instruction", "%06oB %s", (unsigned)w, text);
}

void nd100_dump_cpu(MonDump *d, const Nd100RunResult *res, uint16_t at)
{
    mon_dump_say(d, MON_DUMP_WHY, "%s",
                 res->end == ND100_RUN_ABORTED ? "ended from outside the program" : res->text);
    mon_dump_say(d, MON_DUMP_WHERE, "address %06oB", (unsigned)at);
    mon_dump_set(d, "STOP", "text", "%s", res->text);
    mon_dump_set(d, "STOP", "program_address", "%oB", (unsigned)at);
    mon_dump_set(d, "VERS", "emulator", "nd100x %s", ND100X_DUMP_VERSION);
    mon_dump_set(d, "VERS", "commit", "%s", ND100X_DUMP_COMMIT);
    registers(d, at);
    instruction(d, at);
    /* The frames: an ND-100 program has no one form of a call chain. */
    mon_dump_frame(d, at, gB, NULL);
    mon_dump_say(d, MON_DUMP_CALLS, "the callers are not known (no one form of a chain on the ND-100); L=%oB",
                 (unsigned)gL);

    if (cpu_ring_tracing_enabled())
    {
        static CpuRingEntry ring[LAST_MAX];
        const int n = cpu_ring_snapshot(ring, LAST_MAX);
        for (int i = 0; i < n; i++)
        {
            mon_dump_last_address(d, ring[i].pc);
        }
    }
    else
    {
        mon_dump_not_made(d, "LAST", "the instruction ring is not on");
    }
    tables(d);
    memory(d, at);
}
