/*
 * ndlib_types.h - ndlib shared types: keyboard events and memory access declarations.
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


#ifndef NDLIB_TYPES_H
#define NDLIB_TYPES_H

#include <stdint.h>
#include <stdio.h>
#include <stdbool.h>


/* What the program loaders say of the file they loaded last is asked for by the thread that loaded
 * it. ND100X_CPU_LOCAL: several programs may be loaded at a time, each by a thread of its own. */
#ifdef ND100X_CPU_LOCAL
#define ND_LAST_LOAD static _Thread_local
#else
#define ND_LAST_LOAD static
#endif

// ** KEYBOARD EVENTS **
// Classified keyboard input produced by read_key_event(). Placed here rather
// than in keyboard.h so the mkptypes-generated ndlib_protos.h - which declares
// read_key_event() - can see the full definition regardless of include order.
typedef enum
{
    KEY_NONE = 0,  // No key available
    KEY_CHAR,      // Ordinary typed character (evt.ch)
    KEY_ESCAPE,    // ESC key pressed alone
    KEY_F12,       // F12 function key
    KEY_ALT_DIGIT, // Alt+1..9 (evt.ch is '1'..'9')
    KEY_UNKNOWN,   // Multi-byte input we did not classify (raw in evt.seq)
} KeyType;

typedef struct
{
    KeyType type;
    char ch;     // Ordinary character (KEY_CHAR) or Alt digit (KEY_ALT_DIGIT)
    char seq[8]; // Raw byte sequence - populated for passthrough/KEY_UNKNOWN
    int seqLen;
} KeyEvent;


// Physical memory functions in cpu_mms.c
extern int mms_read_physical_memory(int physical_address, bool privileged);
extern void mms_write_physical_memory(int physical_address, uint16_t value, bool privileged);
extern void mms_dma_write_physical_memory(int physical_address, uint16_t value);
/* Also provided by the cpu module: the -a disassembler records each word a
 * loader deposits (cpu_disasm.c; declared for the cpu module in cpu_types.h). */
extern int g_disasm;
void disasm_addword(uint16_t addr, uint16_t myword);


// ** LOGGING ** (categories, levels and LOG() live in log.h)
#include "log.h"

// ** BPUN **
typedef struct
{
    uint16_t start;              /* octal address before '/' (and '!'): where the preamble's bootstrap lies */
    uint16_t boot;               /* start address of the program: the word after the bootstrap's 125001 (JMP I *+1) */
    uint16_t address;            /* Address where the binary load of the data will start */
    uint16_t checksum;           /* Checksum value */
    uint16_t calculatedChecksum; /* Calculated checksum for verification */
    uint16_t action;             /* Action field - if zero, execution starts at start address */
    uint16_t count;              /* Number of 16-bit words in code stream */
    bool isFloMon;               /* Is this FloMon format (floppy-boot sector) */
    bool hasStart;               /* true when the octal preamble gave a start (a number before '/').
                                  * Also true for a number before a line end, with no '/'.
                                  * A file whose preamble is only NUL bytes before '!' carries no
                                  * start address at all: start stays 0 and means nothing. Example:
                                  * (SYSTEM)DMAC-1915G:BPUN (63 NUL bytes, '!', load 064000B, 070000B
                                  * words). SINTRAN gives such a file its start from outside
                                  * (@DUMP-REENTRANT, @GOTO-USER); DMAC is SINTRAN segment 7, called
                                  * as subroutine MACD by command routine XMACD (ND-60.062.01D
                                  * section 4.2.4.7). */
} BPUN_Header;

// ** PROG (SINTRAN :PROG loadable image) **
// 512-byte header block: 6 big-endian 16-bit words, then padding.
//   Bank 1 data starts at file offset 512.
//   For 2-bank images the Bank 2 words start at file offset 0x20200 (131584, load_prog.c),
//   with no second header (NDInsight prog-fileformat.md 2.2); Bank 2 is reached
//   through the ALTERNATIVE page table.
//   A 1-bank image has firstBank2 == 0xFFFF and lastBank2 == 0x0000 (no data).
typedef struct
{
    uint16_t startAddress;   /* entry point (P register) */
    uint16_t restartAddress; /* restart entry */
    uint16_t firstBank1;     /* first word address of Bank 1 image */
    uint16_t lastBank1;      /* last  word address of Bank 1 image */
    uint16_t firstBank2;     /* first word address of Bank 2 image (0xFFFF if none) */
    uint16_t lastBank2;      /* last  word address of Bank 2 image (0x0000 if none) */
    bool twoBank;            /* true when a Bank 2 image is present */
} PROG_Header;

typedef enum
{
    LOAD_STATE_PREAMBLE,
    LOAD_STATE_ADDRESS,
    LOAD_STATE_COUNT,
    LOAD_STATE_DATA,
    LOAD_STATE_CHECKSUM,
    LOAD_STATE_ACTION,
    LOAD_STATE_FLO_MON_COUNT,
    LOAD_STATE_FLO_MON_LOAD
} LoadState;


/**
 * @brief Copy the header of the most recently loaded BPUN file into *out.
 * @details boot is the program start; start is the preamble's bootstrap. Callers that need the program start ("boot") or
 *          the "action" autostart flag read them from here.
 * @param out Receives the cached header; untouched when the call fails.
 * @return true when a BPUN has been loaded successfully at least once and out
 *         is not NULL, false otherwise.
 */
bool bpun_get_last_header(BPUN_Header *out);

/**
 * @brief Load a BPUN (boot program unprotected) file into physical memory and
 *        cache its header for GetLastBPUNHeader().
 * @param filename Path of the BPUN file, opened with mode "rb".
 * @param verbose  true logs the parsed header fields and the checksum result.
 * @return The bootstrap-loader "boot" address from the file on success, 0 if
 *         the file could not be opened, and -1 if parsing failed.
 */
int bpun_load(const char *filename, bool verbose);

/**
 * @brief Binary load from a boot device. Not implemented - the argument is
 *        ignored and the call always fails.
 * @param bpfile Name of the device or file to load from.
 * @return -1 always.
 */
int bpun_bp_load(const char *bpfile);

/**
 * @brief Copy the header of the most recently loaded :PROG file into *out.
 * @param out Receives the cached header; untouched when the call fails.
 * @return true when a :PROG has been loaded successfully at least once and
 *         out is not NULL, false otherwise.
 */
bool prog_get_last_header(PROG_Header *out);

/**
 * @brief Why the last :PROG load failed, when the file is shorter than its header says.
 * @return The text, or "" when the last load did not fail that way.
 */
const char *prog_last_error(void);

/**
 * @brief Load a SINTRAN :PROG image into physical memory and cache its header
 *        for GetLastPROGHeader().
 * @details Reads the six big-endian 16-bit header words, then the Bank 1 words
 *          from file offset 512 into physical addresses firstBank1..lastBank1.
 *          A 2-bank image is detected but Bank 2 is not written here (it belongs
 *          behind the alternative page table); prog_load_bank2() writes it.
 * @param filename Path of the :PROG file, opened with mode "rb".
 * @param verbose  true logs the header fields and the loaded ranges.
 * @return The program start address (P register) on success, -1 if the file
 *         could not be opened, the header was short, a seek failed, or a bank
 *         could not be read.
 */
int prog_load(const char *filename, bool verbose);

/**
 * @brief Write Bank 2 of a 2-bank :PROG into physical memory.
 * @details Reads the header, then (lastBank2 - firstBank2 + 1) words from file
 *          offset 0x20200 into physical addresses phys_base + firstBank2 onward.
 *          The caller maps the alternative page table onto that area.
 * @param filename  Path of the :PROG file.
 * @param phys_base Physical word address that Bank 2 virtual address 0 maps to.
 * @param verbose   true logs the loaded range.
 * @return Words written; 0 for a 1-bank file; PROG_BANK2_NOT_ON_FILE when the
 *         header asks for a Bank 2 and the file ends before its first page
 *         (nothing written, prog_last_error() gives SINTRAN's warning); -1 on an
 *         open, header, seek or short-read error.
 */
int prog_load_bank2(const char *filename, uint32_t phys_base, bool verbose);

/* prog_load_bank2(): the header asks for a Bank 2, and the file ends before page 64 (byte
 * 0x20000), the page that holds the first Bank 2 word. SINTRAN III VSX/500 L gets NO SUCH PAGE
 * (22B) reading it, gives MON 64B with error 310B and starts the program as a 1-bank program
 * (load_prog.c top). The text is SINTRAN's message 310B (ndmonlib mon_error_text.c). */
#define PROG_BANK2_NOT_ON_FILE      (-2)
#define PROG_BANK2_NOT_ON_FILE_TEXT "WARNING; NO SUCH PAGE IN DATA BANK, PROGRAM STARTS AS 1-BANK"

/* prog_load(): header word 3 (last of bank 1) is below word 2 (first), unsigned. SINTRAN III
 * refuses the file with error 325B before it loads anything (L07 resident 013667B..013766B,
 * measured on lane 2; load_prog.c). Bank 2 empty, or a start address outside the bank, is no
 * error. */
#define PROG_WRONG_FORMAT      (-3)
#define PROG_WRONG_FORMAT_TEXT "WRONG FORMAT IN FILE"

/* prog_load(): Bank 1 needs a page past the file's last page (the file's length rounded up to
 * pages of 2048 bytes). SINTRAN III gives error 22B, NO SUCH PAGE, and the user is at "@" again
 * (lane 2, MON lane low boot 591, (SYSTEM)AIM:PROG; load_prog.c). Nothing is loaded. */
#define PROG_NO_SUCH_PAGE      (-4)
#define PROG_NO_SUCH_PAGE_TEXT "NO SUCH PAGE"

/**
 * @brief Put the console into cbreak mode so keys arrive one at a time without
 *        being echoed.
 * @details POSIX: saves the current termios of file descriptor 0, then clears
 *          ECHO, ECHONL, ICANON and IEXTEN and sets VMIN and VTIME to 0 for a
 *          non-blocking read; SIGTTOU is ignored so the call also works from a
 *          background process. Windows: saves the console mode of the standard
 *          input handle, then clears ENABLE_LINE_INPUT, ENABLE_ECHO_INPUT and
 *          ENABLE_PROCESSED_INPUT and sets ENABLE_WINDOW_INPUT.
 */
void ndlib_setcbreak(void);

/**
 * @brief Restore the console settings saved by setcbreak().
 * @details Does nothing on Windows when no console handle was saved.
 */
void ndlib_unsetcbreak(void);


#endif //
