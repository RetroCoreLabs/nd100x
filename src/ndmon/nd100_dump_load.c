/*
 * nd100_dump_load.c - the dump of an ended program read into a CPU (nd100_dump_load.h).
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * Every number of the file is checked before it is used as an index.
 */
#include "nd100_dump_load.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cJSON.h>

#include <ndmon/mon_path.h>

#include "cpu_protos.h"
#include "nd100_dump.h"

#define PAGE_WORDS  1024u
#define PAGE_BYTES  2048u
#define TABLE_PAGES 64u

static uint32_t get32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24u) | ((uint32_t)p[1] << 16u) | ((uint32_t)p[2] << 8u) | p[3];
}

static uint8_t *read_file(const char *path, size_t *n, char *why, size_t why_max)
{
    FILE *const f = mon_host_open(path, "rb");
    if (!f)
    {
        (void)snprintf(why, why_max, "the file cannot be opened");
        return NULL;
    }
    uint8_t *const p = (uint8_t *)malloc(MON_DUMP_MAX_BYTES + 1u);
    if (p)
    {
        *n = fread(p, 1, MON_DUMP_MAX_BYTES + 1u, f);
    }
    (void)fclose(f);
    if (!p || *n > MON_DUMP_MAX_BYTES)
    {
        (void)snprintf(why, why_max, p ? "the file is larger than a dump can be" : "no memory");
        free(p);
        return NULL;
    }
    return p;
}

/* A block that must be there, whole and of this version (0: any). */
static int need(const MonDumpFile *f, const char *name, uint16_t version, MonDumpBlock *b, char *why,
                size_t why_max)
{
    const int r = mon_dump_file_find(f, name, b, why, why_max);
    if (r < 0)
    {
        return -1;
    }
    if (r == 0)
    {
        (void)snprintf(why, why_max, "the dump has no %.4s block", name);
        return -1;
    }
    if (!b->crc_ok)
    {
        (void)snprintf(why, why_max, "the %.4s block is damaged", name);
        return -1;
    }
    if (b->flags & MON_DUMP_FLAG_NOT_MADE)
    {
        (void)snprintf(why, why_max, "the %.4s block could not be made: %.*s", name,
                       (int)(b->length < 200u ? b->length : 200u), (const char *)b->data);
        return -1;
    }
    if (version != 0 && b->version != version)
    {
        (void)snprintf(why, why_max, "the %.4s block is version %u, this nd100x reads version %u%s", name,
                       (unsigned)b->version, (unsigned)version,
                       b->version < version ? " (an older dump does not say which paging system)" : "");
        return -1;
    }
    return 0;
}

static cJSON *need_json(const MonDumpFile *f, const char *name, char *why, size_t why_max)
{
    MonDumpBlock b;
    if (need(f, name, 0, &b, why, why_max) != 0)
    {
        return NULL;
    }
    cJSON *const o = cJSON_ParseWithLength((const char *)b.data, b.length);
    if (!cJSON_IsObject(o))
    {
        (void)snprintf(why, why_max, "the %.4s block is not a JSON object", name);
        cJSON_Delete(o);
        return NULL;
    }
    return o;
}

static const char *text_of(const cJSON *o, const char *key)
{
    const cJSON *const v = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

/* A register of REGS ("nnnB"): 0, or -1 with why. */
static int reg(const cJSON *regs, const char *name, uint16_t *out, char *why, size_t why_max)
{
    const char *const t = text_of(regs, name);
    char *end = NULL;
    const unsigned long v = t ? strtoul(t, &end, 8) : 0;
    if (!t || end == t || strcmp(end, "B") != 0 || v > 0xFFFFul)
    {
        (void)snprintf(why, why_max, "the register %s is not in the dump", name);
        return -1;
    }
    *out = (uint16_t)v;
    return 0;
}

/* The registers of every level; then those of the CPU, with STS (level, paging, extended addressing)
 * first: the level's own registers are found by it. */
static int registers(const cJSON *regs, char *why, size_t why_max)
{
    static const struct
    {
        const char *name;
        int index;
    } level_regs[] = {{"STS", _STS}, {"D", _D},   {"P", _P},   {"B", _B},   {"L", _L},   {"A", _A},
                      {"T", _T},     {"X", _X},   {"U0", _U0}, {"U1", _U1}, {"U2", _U2}, {"U3", _U3},
                      {"U4", _U4},   {"U5", _U5}, {"U6", _U6}, {"U7", _U7}};
    char name[24];
    for (unsigned level = 0; level < 16u; level++)
    {
        for (size_t i = 0; i < sizeof level_regs / sizeof level_regs[0]; i++)
        {
            (void)snprintf(name, sizeof name, "%s.%u", level_regs[i].name, level);
            if (reg(regs, name, &g_reg->reg[level][level_regs[i].index], why, why_max) != 0)
            {
                return -1;
            }
        }
        (void)snprintf(name, sizeof name, "PCR.%u", level);
        if (reg(regs, name, &g_reg->reg_PCR[level], why, why_max) != 0)
        {
            return -1;
        }
    }
    uint16_t sts = 0;
    uint16_t pil = 0;
    uint16_t p = 0;
    const struct
    {
        const char *name;
        uint16_t *at;
    } cpu_regs[] = {
        {"STS", &sts},             {"PIL", &pil},             {"P", &p},
        {"PGS", &g_reg->reg_PGS},  {"PVL", &g_reg->reg_PVL},  {"IIC", &g_reg->reg_IIC},
        {"IID", &g_reg->reg_IID},  {"IIE", &g_reg->reg_IIE},  {"PID", &g_reg->reg_PID},
        {"PIE", &g_reg->reg_PIE},  {"PES", &g_reg->reg_PES},  {"PEA", &g_reg->reg_PEA},
        {"PANS", &g_reg->reg_PANS}, {"PANC", &g_reg->reg_PANC}, {"OPR", &g_reg->reg_OPR},
        {"LMP", &g_reg->reg_LMP},  {"CSR", &g_reg->reg_CSR},  {"ALD", &g_reg->reg_ALD},
        {"PGC", &g_reg->reg_PGC},  {"CCL", &g_reg->reg_CCL},  {"LCIL", &g_reg->reg_LCIL},
        {"UCIL", &g_reg->reg_UCIL}, {"ECCR", &g_reg->reg_ECCR}, {"EA", &gEA},
    };
    for (size_t i = 0; i < sizeof cpu_regs / sizeof cpu_regs[0]; i++)
    {
        if (reg(regs, cpu_regs[i].name, cpu_regs[i].at, why, why_max) != 0)
        {
            return -1;
        }
    }
    g_reg->reg_STS = (uint16_t)(sts & 0xFF00u);
    if (gPIL != pil)
    {
        (void)snprintf(why, why_max, "the level in STS is %u and PIL is %u", (unsigned)gPIL, (unsigned)pil);
        return -1;
    }
    gPC = p; /* the instruction that failed; P.n is where the CPU stood */
    return 0;
}

/* MAP (nd100_dump.c), after the registers: where an entry lies in the shadow memory is by STS and the
 * level's PCR, as it was when the entry was read. */
static int tables(const MonDumpBlock *map, char *why, size_t why_max)
{
    if (map->length < 8u || map->length % 8u != 0 || map->data[0] != 'F')
    {
        (void)snprintf(why, why_max, "the MAP block is damaged");
        return -1;
    }
    const uint32_t mms = get32(&map->data[4]);
    if (mms != 1u && mms != 2u)
    {
        (void)snprintf(why, why_max, "the paging system %u is not 1 or 2", (unsigned)mms);
        return -1;
    }
    const MMSType type = mms == 2u ? MMS2 : MMS1;
#ifdef ND100X_CPU_LOCAL
    if (type != g_mms_type)
    {
        (void)snprintf(why, why_max, "the program ran with paging system %u, the CPUs here have the other",
                       (unsigned)mms);
        return -1;
    }
#endif
    g_mms_type = type;
    mms_destroy_paging_tables();
    if (!mms_create_paging_tables())
    {
        (void)snprintf(why, why_max, "no memory for the page tables");
        return -1;
    }
    const bool sixteen = type == MMS2 && (g_reg->reg_PCR[gPIL] & (1u << 2u)) != 0;
    for (size_t at = 8u; at < map->length; at += 8u)
    {
        const uint8_t *const e = &map->data[at];
        const uint32_t number = ((uint32_t)e[2] << 8u) | e[3];
        const uint32_t value = get32(&e[4]);
        if (e[0] == 'C' && e[1] < 16u)
        {
            if (g_reg->reg_PCR[e[1]] != value)
            {
                (void)snprintf(why, why_max, "the MAP and REGS blocks have different PCR of level %u", e[1]);
                return -1;
            }
        }
        else if (e[0] == 'T' && e[1] < (sixteen ? 16u : 4u) && number < TABLE_PAGES)
        {
            (void)mms_update_page_table_entry(e[1], number, sixteen ? Sixteen : Four, value);
        }
        else
        {
            (void)snprintf(why, why_max, "the MAP block has an entry that is not understood");
            return -1;
        }
    }
    return 0;
}

static int memory(const MonDumpBlock *mem, Nd100LoadedDump *out, char *why, size_t why_max)
{
    const uint32_t pages = g_nd_memsize / PAGE_WORDS;
    out->here = (uint8_t *)calloc(1, pages / 8u + 1u);
    out->cut = (mem->flags & MON_DUMP_FLAG_CUT) != 0;
    if (!out->here)
    {
        (void)snprintf(why, why_max, "no memory");
        return -1;
    }
    if (mem->length < 4u || get32(mem->data) != PAGE_BYTES)
    {
        (void)snprintf(why, why_max, "the pages of the MEM block are not of %u bytes", PAGE_BYTES);
        return -1;
    }
    for (size_t at = 4u; at < mem->length;)
    {
        const uint8_t *const r = &mem->data[at];
        const size_t left = mem->length - at;
        if (left < 12u || ((r[1] & 3u) == 0 && left - 12u < PAGE_BYTES))
        {
            (void)snprintf(why, why_max, "the MEM block is damaged");
            return -1;
        }
        const uint32_t page = get32(&r[8]);
        const bool body = (r[1] & 3u) == 0;
        if (page >= pages)
        {
            (void)snprintf(why, why_max, "the dump has physical page %u, this machine's memory has %u",
                           (unsigned)page, (unsigned)pages);
            return -1;
        }
        for (uint32_t i = 0; body && i < PAGE_WORDS; i++)
        {
            const uint8_t *const w = &r[12u + 2u * i];
            (void)Dbg_WritePhysicalMemory(page * PAGE_WORDS + i, (uint16_t)((w[0] << 8u) | w[1]));
        }
        if (body || (r[1] & 1u) != 0) /* a page of zeros is as the CPU starts */
        {
            out->here[page / 8u] |= (uint8_t)(1u << (page % 8u));
        }
        at += 12u + (body ? PAGE_BYTES : 0u);
    }
    return 0;
}

static int load(const MonDumpFile *f, Nd100LoadedDump *out, char *why, size_t why_max)
{
    MonDumpBlock map;
    MonDumpBlock mem;
    MonDumpBlock end;
    if (strcmp(f->kind, MON_DUMP_KIND_ND100) != 0)
    {
        (void)snprintf(why, why_max, "it is the dump of a program of kind %s, not of an ND-100 program", f->kind);
        return -1;
    }
    /* a dump that was cut off has no END block: the walk over the blocks says so */
    MonDumpFile walk = *f;
    int more = 1;
    while (more == 1)
    {
        more = mon_dump_file_next(&walk, &end, why, why_max);
    }
    if (more < 0 || need(f, "MAP ", ND100_DUMP_MAP_VERSION, &map, why, why_max) != 0 ||
        need(f, "MEM ", 0, &mem, why, why_max) != 0)
    {
        return -1;
    }
    cJSON *const regs = need_json(f, "REGS", why, why_max);
    cJSON *const stop = regs ? need_json(f, "STOP", why, why_max) : NULL;
    cJSON *const prog = stop ? need_json(f, "PROG", why, why_max) : NULL;
    int r = -1;
    if (prog)
    {
        const char *const text = text_of(stop, "text");
        const char *const reason = text_of(stop, "reason");
        const char *const name = text_of(prog, "name");
        (void)snprintf(out->text, sizeof out->text, "%s", text && *text ? text : (reason ? reason : ""));
        (void)snprintf(out->program, sizeof out->program, "%s", name ? name : "");
        r = memory(&mem, out, why, why_max) != 0 || registers(regs, why, why_max) != 0 ||
                    tables(&map, why, why_max) != 0
                ? -1
                : 0;
    }
    cJSON_Delete(regs);
    cJSON_Delete(stop);
    cJSON_Delete(prog);
    return r;
}

int nd100_dump_load(const char *path, Nd100LoadedDump *out, char *why, size_t why_max)
{
    size_t n = 0;
    if (!path || !out || !why || why_max == 0 || !cpu_bound())
    {
        return -1;
    }
    memset(out, 0, sizeof *out);
    uint8_t *const p = read_file(path, &n, why, why_max);
    if (!p)
    {
        return -1;
    }
    MonDumpFile f;
    const int r =
        mon_dump_file_open(&f, p, n, why, why_max) != 0 ? -1 : load(&f, out, why, why_max);
    free(p);
    if (r != 0)
    {
        nd100_dump_unload(out);
        return -1;
    }
    out->cpu = cpu_bound();
    out->cpu->pages_here = out->here;
    cpu_set_run_mode(CPU_PAUSED);
    return 0;
}

void nd100_dump_unload(Nd100LoadedDump *d)
{
    if (!d)
    {
        return;
    }
    if (d->cpu)
    {
        d->cpu->pages_here = NULL;
        d->cpu = NULL;
    }
    free(d->here);
    d->here = NULL;
}
