/*
 * cpu_recorder.c - Code and write recorder (see cpu_recorder.h for the switches and the formats).
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Copyright (c) 2026 Ronny Hansen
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
 */

#include "cpu_recorder.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cpu_types.h"
#include "cpu_protos.h"
#include "log.h"

bool g_rec_code_on = false;
bool g_rec_writes_on = false;

/* -- Code record ---------------------------------------------------------------------------- */

/* One key packed in 64 bits: physical (26 bits), virtual (16), page table + 1 (5; 0 = none),
 * level (4). Bit 63 marks a used slot, so the all-zero key (physical 0, virtual 0, no page
 * table, level 0) is still a real key. */
#define KEY_USED      (1ull << 63u)
#define KEY_PHYS_BITS 26u
#define KEY_VIRT_SHIFT 26u
#define KEY_PT_SHIFT   42u
#define KEY_LEVEL_SHIFT 47u

#define CODE_TABLE_START 65536u /* slots; grows by doubling at half full */

typedef struct
{
    uint64_t key;
    uint64_t hits;
} CodeSlot;

static CodeSlot *s_code = NULL;
static size_t s_code_size = 0;  /* slots, a power of two */
static size_t s_code_used = 0;
static uint64_t s_code_lost = 0; /* fetches not counted because the table could not grow */
static FILE *s_code_file = NULL;
static bool s_atexit_done = false;

static uint64_t make_key(uint32_t phys, uint16_t virt, int pt, int level)
{
    const uint64_t ptf = (pt < 0) ? 0u : (uint64_t)(pt + 1);
    return KEY_USED | ((uint64_t)phys & ((1ull << KEY_PHYS_BITS) - 1u)) |
           ((uint64_t)virt << KEY_VIRT_SHIFT) | ((ptf & 0x1Fu) << KEY_PT_SHIFT) |
           (((uint64_t)level & 0xFu) << KEY_LEVEL_SHIFT);
}

static size_t slot_of(uint64_t key, size_t size)
{
    /* Fibonacci hashing: the top bits of key * 2^64/phi. size is a power of two. */
    const uint64_t h = key * 0x9E3779B97F4A7C15ull;
    return (size_t)(h >> 32u) & (size - 1u);
}

static CodeSlot *find_slot(CodeSlot *table, size_t size, uint64_t key)
{
    size_t i = slot_of(key, size);
    while (table[i].key != 0 && table[i].key != key)
    {
        i = (i + 1u) & (size - 1u);
    }
    return &table[i];
}

/* Double the table. Allocation happens only here, once per doubling, never per fetch. */
static int grow_code_table(void)
{
    const size_t new_size = s_code_size * 2u;
    CodeSlot *const t = calloc(new_size, sizeof *t);
    if (t == NULL)
    {
        return -1;
    }
    for (size_t i = 0; i < s_code_size; i++)
    {
        if (s_code[i].key != 0)
        {
            *find_slot(t, new_size, s_code[i].key) = s_code[i];
        }
    }
    free(s_code);
    s_code = t;
    s_code_size = new_size;
    return 0;
}

static void code_hit(uint32_t phys, uint16_t virt, int pt, int level)
{
    const uint64_t key = make_key(phys, virt, pt, level);
    CodeSlot *s = find_slot(s_code, s_code_size, key);
    if (s->key == 0)
    {
        if ((s_code_used + 1u) * 2u > s_code_size)
        {
            if (grow_code_table() != 0)
            {
                if (s_code_lost == 0)
                {
                    LOG(LOG_CAT_CPU, LOG_ERROR,
                        "code record: out of memory at %zu entries; fetches are no longer counted",
                        s_code_used);
                }
                s_code_lost++;
                return;
            }
            s = find_slot(s_code, s_code_size, key);
        }
        s->key = key;
        s_code_used++;
    }
    s->hits++;
}

static void finish_at_exit(void)
{
    (void)recorder_finish();
}

static void arm_atexit(void)
{
    if (!s_atexit_done)
    {
        s_atexit_done = (atexit(finish_at_exit) == 0);
    }
}

int recorder_code_start(const char *path, char *why, size_t why_len)
{
    if (path == NULL || path[0] == '\0')
    {
        (void)snprintf(why, why_len, "code record: no file named");
        return -1;
    }
    if (s_code_file != NULL)
    {
        (void)snprintf(why, why_len, "code record: already started");
        return -1;
    }
    s_code = calloc(CODE_TABLE_START, sizeof *s_code);
    if (s_code == NULL)
    {
        (void)snprintf(why, why_len, "code record: out of memory");
        return -1;
    }
    s_code_file = fopen(path, "w");
    if (s_code_file == NULL)
    {
        (void)snprintf(why, why_len, "code record: cannot create %s", path);
        free(s_code);
        s_code = NULL;
        return -1;
    }
    s_code_size = CODE_TABLE_START;
    s_code_used = 0;
    s_code_lost = 0;
    arm_atexit();
    g_rec_code_on = true;
    return 0;
}

uint16_t recorder_fetch(uint16_t pc)
{
    /* The page table before the fetch, from the same PCR the translation reads. */
    const int pt = mms_page_table_for_fetch(pc);
    const int level = gPIL;
    int pa = -1;
    const int word = mms_fetch_virtual_memory_at(pc, false, &pa);
    if (pa >= 0)
    {
        code_hit((uint32_t)pa, pc, pt, level);
    }
    return (uint16_t)word;
}

static int compare_slots(const void *a, const void *b)
{
    const CodeSlot *const x = a;
    const CodeSlot *const y = b;
    /* Sort order physical, virtual, page table, level: the low bits of the key first. */
    const uint64_t kx = x->key & ~KEY_USED;
    const uint64_t ky = y->key & ~KEY_USED;
    const uint64_t px = kx & ((1ull << KEY_PHYS_BITS) - 1u);
    const uint64_t py = ky & ((1ull << KEY_PHYS_BITS) - 1u);
    if (px != py)
    {
        return (px < py) ? -1 : 1;
    }
    const uint64_t rx = kx >> KEY_PHYS_BITS;
    const uint64_t ry = ky >> KEY_PHYS_BITS;
    if (rx != ry)
    {
        return (rx < ry) ? -1 : 1;
    }
    return 0;
}

static int write_code_file(void)
{
    size_t n = 0;
    for (size_t i = 0; i < s_code_size; i++)
    {
        if (s_code[i].key != 0)
        {
            s_code[n++] = s_code[i]; /* compact in place: n <= i */
        }
    }
    qsort(s_code, n, sizeof *s_code, compare_slots);

    FILE *const f = s_code_file;
    int rc = 0;
    if (fprintf(f, "# nd100x code record: %zu entries\n", n) < 0)
    {
        rc = -1;
    }
    if (s_code_lost != 0)
    {
        (void)fprintf(f, "# INCOMPLETE: %llu fetches not counted (out of memory)\n",
                      (unsigned long long)s_code_lost);
    }
    (void)fprintf(f, "# PHYSICAL VIRTUAL LEVEL PT HITS  (octal except PT and HITS)\n");
    for (size_t i = 0; i < n && rc == 0; i++)
    {
        const uint64_t k = s_code[i].key;
        const unsigned phys = (unsigned)(k & ((1ull << KEY_PHYS_BITS) - 1u));
        const unsigned virt = (unsigned)((k >> KEY_VIRT_SHIFT) & 0xFFFFu);
        const unsigned ptf = (unsigned)((k >> KEY_PT_SHIFT) & 0x1Fu);
        const unsigned level = (unsigned)((k >> KEY_LEVEL_SHIFT) & 0xFu);
        char pt[8];
        if (ptf == 0)
        {
            (void)snprintf(pt, sizeof pt, "-");
        }
        else
        {
            (void)snprintf(pt, sizeof pt, "%u", ptf - 1u);
        }
        if (fprintf(f, "%08o %06o %02o %s %llu\n", phys, virt, level, pt,
                    (unsigned long long)s_code[i].hits) < 0)
        {
            rc = -1;
        }
    }
    if (fclose(f) != 0)
    {
        rc = -1;
    }
    return rc;
}

size_t recorder_code_entries(void)
{
    return g_rec_code_on ? s_code_used : 0u;
}

uint64_t recorder_code_hits(uint32_t physical_address, uint16_t virtual_address, int page_table,
                            int level)
{
    if (s_code == NULL)
    {
        return 0;
    }
    const uint64_t key = make_key(physical_address, virtual_address, page_table, level);
    const CodeSlot *const s = find_slot(s_code, s_code_size, key);
    return (s->key == key) ? s->hits : 0u;
}

/* -- Write record --------------------------------------------------------------------------- */

typedef struct
{
    uint32_t first;
    uint32_t last; /* included */
} PhysRange;

#define WRITE_PAGE_BITS 32768u /* 1K-word pages: covers 2^25 words, as the watchpoint map */

static PhysRange s_ranges[RECORDER_MAX_RANGES];
static int s_range_count = 0;
static uint8_t s_range_pages[WRITE_PAGE_BITS / 8u];
static FILE *s_write_file = NULL;

/* Parse one number: octal with an optional trailing B, or 0x hexadecimal. */
static int parse_number(const char **p, uint32_t *out)
{
    const char *s = *p;
    char *end = NULL;
    unsigned long v;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
    {
        v = strtoul(s + 2, &end, 16);
        if (end == s + 2)
        {
            return -1;
        }
    }
    else
    {
        v = strtoul(s, &end, 8);
        if (end == s)
        {
            return -1;
        }
        if (*end == 'B' || *end == 'b')
        {
            end++;
        }
    }
    if (v > 0xFFFFFFFFul)
    {
        return -1;
    }
    *out = (uint32_t)v;
    *p = end;
    return 0;
}

static const char *skip_blanks(const char *s)
{
    while (*s == ' ' || *s == '\t')
    {
        s++;
    }
    return s;
}

/* The end of a ranges-file line: the end of the text, a comment (#) or the line break. */
static bool is_line_end(char c)
{
    return c == '\0' || c == '#' || c == '\n' || c == '\r';
}

/* One line of the ranges file; 1 = a range added, 0 = empty line, -1 = error. */
static int parse_range_line(const char *line)
{
    const char *s = skip_blanks(line);
    if (is_line_end(*s))
    {
        return 0;
    }
    uint32_t first = 0;
    uint32_t last = 0;
    if (parse_number(&s, &first) != 0)
    {
        return -1;
    }
    s = skip_blanks(s);
    if (*s == '-')
    {
        s = skip_blanks(s + 1);
    }
    if (is_line_end(*s))
    {
        last = first;
    }
    else if (parse_number(&s, &last) != 0)
    {
        return -1;
    }
    s = skip_blanks(s);
    if (!is_line_end(*s) || last < first ||
        s_range_count >= RECORDER_MAX_RANGES)
    {
        return -1;
    }
    s_ranges[s_range_count].first = first;
    s_ranges[s_range_count].last = last;
    s_range_count++;
    for (uint32_t pg = first >> 10u; pg <= (last >> 10u); pg++)
    {
        const uint32_t i = pg & (WRITE_PAGE_BITS - 1u);
        s_range_pages[i >> 3u] = (uint8_t)(s_range_pages[i >> 3u] | (1u << (i & 7u)));
    }
    return 1;
}

static int read_ranges(const char *path, char *why, size_t why_len)
{
    FILE *const f = fopen(path, "r");
    if (f == NULL)
    {
        (void)snprintf(why, why_len, "write record: cannot open the ranges file %s", path);
        return -1;
    }
    char line[256];
    int lineno = 0;
    s_range_count = 0;
    memset(s_range_pages, 0, sizeof s_range_pages);
    while (fgets(line, sizeof line, f) != NULL)
    {
        lineno++;
        if (parse_range_line(line) < 0)
        {
            (void)snprintf(why, why_len, "write record: %s line %d: not a range (START END)",
                           path, lineno);
            (void)fclose(f);
            return -1;
        }
    }
    (void)fclose(f);
    if (s_range_count == 0)
    {
        (void)snprintf(why, why_len, "write record: no ranges in %s", path);
        return -1;
    }
    return 0;
}

int recorder_writes_start(const char *ranges_path, const char *log_path, char *why,
                          size_t why_len)
{
    if (ranges_path == NULL || ranges_path[0] == '\0')
    {
        (void)snprintf(why, why_len, "write record: no ranges file named");
        return -1;
    }
    if (s_write_file != NULL)
    {
        (void)snprintf(why, why_len, "write record: already started");
        return -1;
    }
    if (read_ranges(ranges_path, why, why_len) != 0)
    {
        return -1;
    }
    char def[1024];
    if (log_path == NULL || log_path[0] == '\0')
    {
        const int n = snprintf(def, sizeof def, "%s.log", ranges_path);
        if (n < 0 || (size_t)n >= sizeof def)
        {
            (void)snprintf(why, why_len, "write record: ranges file name too long");
            return -1;
        }
        log_path = def;
    }
    s_write_file = fopen(log_path, "w");
    if (s_write_file == NULL)
    {
        (void)snprintf(why, why_len, "write record: cannot create %s", log_path);
        return -1;
    }
    (void)fprintf(s_write_file, "# nd100x write record: %d ranges from %s\n", s_range_count,
                  ranges_path);
    for (int i = 0; i < s_range_count; i++)
    {
        (void)fprintf(s_write_file, "# range %08o-%08o\n", (unsigned)s_ranges[i].first,
                      (unsigned)s_ranges[i].last);
    }
    (void)fprintf(s_write_file,
                  "# PHYSICAL OLD NEW P LEVEL PCR PT APT SOURCE  (octal except PT and APT)\n");
    arm_atexit();
    g_rec_writes_on = true;
    return 0;
}

int recorder_writes_start_spec(const char *spec, char *why, size_t why_len)
{
    if (spec == NULL)
    {
        (void)snprintf(why, why_len, "write record: no ranges file named");
        return -1;
    }
    char ranges[1024];
    const int n = snprintf(ranges, sizeof ranges, "%s", spec);
    if (n < 0 || (size_t)n >= sizeof ranges)
    {
        (void)snprintf(why, why_len, "write record: file name too long");
        return -1;
    }
    char *const comma = strchr(ranges, ',');
    const char *log_path = NULL;
    if (comma != NULL)
    {
        *comma = '\0';
        log_path = comma + 1;
    }
    return recorder_writes_start(ranges, log_path, why, why_len);
}

bool recorder_write_is_watched(int physical_address)
{
    if (physical_address < 0)
    {
        return false;
    }
    const uint32_t pa = (uint32_t)physical_address;
    const uint32_t i = (pa >> 10u) & (WRITE_PAGE_BITS - 1u);
    if ((s_range_pages[i >> 3u] & (1u << (i & 7u))) == 0)
    {
        return false;
    }
    for (int r = 0; r < s_range_count; r++)
    {
        if (pa >= s_ranges[r].first && pa <= s_ranges[r].last)
        {
            return true;
        }
    }
    return false;
}

static void put_word(char *buf, size_t len, int32_t v)
{
    if (v < 0)
    {
        (void)snprintf(buf, len, "------");
    }
    else
    {
        (void)snprintf(buf, len, "%06o", (unsigned)v & 0xFFFFu); /* a 16-bit word */
    }
}

static void put_pt(char *buf, size_t len, int pt)
{
    if (pt < 0)
    {
        (void)snprintf(buf, len, "-");
    }
    else
    {
        (void)snprintf(buf, len, "%d", pt & 0xF); /* 0..15 */
    }
}

void recorder_write_log(int physical_address, int32_t old_value, int32_t new_value,
                        bool from_dma)
{
    if (s_write_file == NULL)
    {
        return;
    }
    char o[12];
    char n[12];
    char pt[12];
    char apt[12];
    const int level = gPIL;
    const uint16_t pcr = g_reg->reg_PCR[level];
    put_word(o, sizeof o, old_value);
    put_word(n, sizeof n, new_value);
    put_pt(pt, sizeof pt, mms_page_table_of_pcr(pcr, false));
    put_pt(apt, sizeof apt, mms_page_table_of_pcr(pcr, true));
    (void)fprintf(s_write_file, "%08o %s %s %06o %02o %06o %s %s %s\n",
                  (unsigned)physical_address, o, n, (unsigned)gPC, (unsigned)level,
                  (unsigned)pcr, pt, apt, from_dma ? "DMA" : "CPU");
}

/* -- End ------------------------------------------------------------------------------------ */

int recorder_finish(void)
{
    int rc = 0;
    if (s_code_file != NULL)
    {
        g_rec_code_on = false;
        if (write_code_file() != 0)
        {
            LOG(LOG_CAT_CPU, LOG_ERROR, "code record: the file was not written completely");
            rc = -1;
        }
        s_code_file = NULL;
        free(s_code);
        s_code = NULL;
        s_code_size = 0;
        s_code_used = 0;
    }
    if (s_write_file != NULL)
    {
        g_rec_writes_on = false;
        if (fclose(s_write_file) != 0)
        {
            LOG(LOG_CAT_CPU, LOG_ERROR, "write record: the log was not written completely");
            rc = -1;
        }
        s_write_file = NULL;
        s_range_count = 0;
    }
    return rc;
}
