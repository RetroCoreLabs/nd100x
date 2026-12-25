/*
 * cpu_recorder.h - Code and write recorder: which words the CPU fetched as instructions, and every
 * write into chosen physical address ranges, written to text files at the end of the run.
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
 *
 * The recorder only looks. It never changes what the CPU does: the fetch it makes is the same
 * translation and the same read the normal fetch makes (mms_fetch_virtual_memory_at), and the
 * write record reads the old and new word without going through the memory system's read path
 * (no ECC check, no watchpoint, no bank read).
 *
 * Switches (both off by default; a command-line value wins over the INI value):
 *   --record-code=FILE               [runtime] record_code = FILE
 *   --record-writes=RANGES[,LOG]     [runtime] record_writes = RANGES[,LOG]
 *
 * Code record file, written once at the end of the run (ordered end, Ctrl-C, SIGTERM, SIGHUP,
 * or exit()): one line per distinct (physical, virtual, page table, level), sorted by physical
 * address, then virtual, page table, level:
 *   PHYSICAL VIRTUAL LEVEL PT HITS
 * PHYSICAL (8 digits), VIRTUAL (6) and LEVEL are octal; PT is the page table number in decimal,
 * "-" when no page table was used (paging off, or ring 3 reading the page-table shadow memory);
 * HITS is decimal, the number of instruction fetches of that word with that key.
 *
 * Ranges file for the write record: one range per line, "START END", "START-END" or one address.
 * Numbers are octal (a trailing B is allowed) or hexadecimal with 0x. END is included. '#' starts
 * a comment. At most RECORDER_MAX_RANGES ranges.
 *
 * Write log, one line per write into a range, in the order the writes happened:
 *   PHYSICAL OLD NEW P LEVEL PCR PT APT SOURCE
 * all octal except PT/APT (decimal, "-" when paging is off). OLD and NEW are "------" when the
 * word is in a memory bank that is not local RAM (its read may act, so it is not read). P is the
 * P register of the current level at the time of the write; it has already moved past the
 * instruction word (measured in tests/test_recorder.c: an STA at 000000B logs P = 000001B).
 * PT and APT are the page tables the
 * PCR names for a normal and for an alternative-page-table access (mms_page_table_of_pcr); the
 * physical write itself does not say which of the two was used, so both are given, with the PCR.
 * SOURCE is CPU, or DMA for a write from the memory bus (mms_dma_write_physical_memory).
 *
 * The recorder is one per process, like the debugger's watchpoints.
 */

#ifndef CPU_RECORDER_H
#define CPU_RECORDER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RECORDER_MAX_RANGES 256

/* Hot-path gates. False unless the recorder was started; tested once per instruction fetch
 * (cpu.c private_cpu_tick) and once per physical memory write (cpu_mms.c). */
extern bool g_rec_code_on;
extern bool g_rec_writes_on;

/**
 * @brief Start the code record. The file is created now (so a bad path fails at once) and
 *        written at recorder_finish().
 * @param path Output file.
 * @param why Buffer for the reason on failure.
 * @param why_len Size of why.
 * @return 0 on success, -1 on failure (why filled).
 */
int recorder_code_start(const char *path, char *why, size_t why_len);

/**
 * @brief Start the write record.
 * @param ranges_path File with the physical ranges to watch.
 * @param log_path Output log; NULL means ranges_path with ".log" added.
 * @param why Buffer for the reason on failure.
 * @param why_len Size of why.
 * @return 0 on success, -1 on failure (bad ranges file, no ranges, log cannot be created).
 */
int recorder_writes_start(const char *ranges_path, const char *log_path, char *why,
                          size_t why_len);

/**
 * @brief Start the write record from a spec "RANGES[,LOG]" (the form of --record-writes).
 * @param spec The switch value.
 * @param why Buffer for the reason on failure.
 * @param why_len Size of why.
 * @return 0 on success, -1 on failure.
 */
int recorder_writes_start_spec(const char *spec, char *why, size_t why_len);

/**
 * @brief Fetch the instruction word at P of the current level and count it in the code record.
 *        Only called when g_rec_code_on is set; does the same fetch as the normal path.
 * @param pc The virtual address to fetch from.
 * @return The word fetched (0 when the translation refused, as mms_fetch_virtual_memory).
 */
uint16_t recorder_fetch(uint16_t pc);

/**
 * @brief Whether a physical word is inside one of the write ranges.
 * @param physical_address Word address.
 * @return true when the write must be logged.
 */
bool recorder_write_is_watched(int physical_address);

/**
 * @brief Append one write to the write log.
 * @param physical_address Word address written.
 * @param old_value Word before the write, -1 when not read.
 * @param new_value Word after the write, -1 when not read.
 * @param from_dma true for a write from the memory bus.
 */
void recorder_write_log(int physical_address, int32_t old_value, int32_t new_value,
                        bool from_dma);

/**
 * @brief Write the code record, close the write log and turn both off. Safe to call more than
 *        once and when nothing was started (then it does nothing and makes no file).
 * @return 0 on success, -1 when a file could not be written completely.
 */
int recorder_finish(void);

/**
 * @brief Number of distinct keys in the code record (for tests).
 * @return The count; 0 when off.
 */
size_t recorder_code_entries(void);

/**
 * @brief Hit count of one key of the code record (for tests).
 * @param physical_address Physical word address.
 * @param virtual_address Virtual address.
 * @param page_table Page table number, -1 for none.
 * @param level Interrupt level.
 * @return The hits, 0 when the key is not there.
 */
uint64_t recorder_code_hits(uint32_t physical_address, uint16_t virtual_address, int page_table,
                            int level);

#endif /* CPU_RECORDER_H */
