/*
 * load_prog.c - SINTRAN :PROG loadable-image loader (one or two banks).
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Copyright (c) 2025 Ronny Hansen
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

/*
 * SINTRAN :PROG loadable-image loader.
 *
 * File layout (NDInsight SINTRAN/File-Formats/prog-fileformat.md sections 1, 2.2 and 3.2):
 *   Header : one 256-word (512-byte) block at file offset 0
 *   Bank 1 : from file offset 0x200 (512), virtual first..last of the NORMAL page table
 *   Bank 2 : from file offset 0x20200 (131584: the header block and then 64K words for Bank 1),
 *            virtual first..last of the ALTERNATIVE page table [2-bank only]. There is NO
 *            second header; 0x20000..0x201FF is the Bank 1 address space 0177400B..0177777B.
 * The file length of NDInsight XMSG-IN-L03.PROG (Bank 2 000000B..057511B, 24394 words) is
 * exactly 0x20200 + 2 * 24394 = 0x2C094.
 * Bank 2 at 0x20200 is measured: (SYSTEM)FORTRAN-100-F02:PROG (Bank 2 000000B..027056B) under
 * SINTRAN III VSX/500 L on nd100x (lane 2), its data space read at its first 321B call
 * (ND100X_GUEST_MON_DUMP), held the file words from 0x20200 on: 11756 of the 11823 words equal
 * (the rest written by the program before that call); from 0x20000 only 800 were equal. With
 * Bank 2 read from 0x20000 the program read its device numbers from the wrong words and took
 * device 0 for its terminal. prog-fileformat.md says 0x20000. Only a Bank 2 that starts at
 * virtual 0 was measured; that a Bank 2 starting higher is read from 0x20200 too is an
 * inference.
 *
 * Header block (all 16-bit big-endian):
 *   [0] Start address     [1] Restart address
 *   [2] First addr Bank 1 [3] Last addr Bank 1
 *   [4] First addr Bank 2 [5] Last addr Bank 2
 *   [6] Debug first       [7] Debug last (part at 0x40000, not loaded here)
 *
 * Words to load per bank = (Last - First) + 1. A 1-bank image has
 * First Bank 2 == 0xFFFF and Last Bank 2 == 0x0000 (no data).
 *
 * When SINTRAN III loads a Bank 2: the routine behind RECOVER, DUMP and the two-bank recover
 * (2BREC 013641B, 2BDBR 013635B, 2BSRE 013637B, 2BDUM 013631B in SYMBOL-1-LIST of SINTRAN III
 * VSX/500 L; resident code, NDInsight tools/sintran-segment-carver/versions/L-VSX-500/resident/
 * SINTRAN-DATA_commoncode.bin) reads the header words through X and does, from 013703B:
 *   LDD ,X 4 / SKP IF DD MGRE SA / JMP (no Bank 2)   - Bank 2 only when Last >= First, unsigned
 *   LDT ,X 6 / SKP IF DT EQL 0  / JMP (no Bank 2)    - and only when word 6 is 0
 * Bank 1 is checked the same way from 013667B (LDD ,X 2 / SKP IF DD MGRE SA). So FFFF/0000 is
 * one case of "Last below First", and a file whose words 4 to 7 are 0 0 1 0 (FMAC-1920C,
 * DITAP:PROG on cv/BD.IMG) has no Bank 2. What word 6 means to SINTRAN is not known (this file
 * calls words 6 and 7 the debug part); only that a word 6 other than 0 leaves Bank 2 out is read
 * from the code. That X points at header word 0 is an inference from the Bank 1 test at X+2.
 */

#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#include "ndlib_types.h"
#include "ndlib_protos.h"

#define PROG_HEADER_BYTES      512
#define PROG_BANK2_DATA_OFFSET 0x20200 /* 131584: the first Bank 2 word, no header */

/* Declared here (not via cpu_protos.h, which needs the whole CPU type set) to
 * keep the loader dependency-light, mirroring load_bpun.c. */

/* Most-recently parsed :PROG header, for callers that need start/restart. */
ND_LAST_LOAD PROG_Header s_last_prog_header;
ND_LAST_LOAD bool s_last_prog_valid = false;

/* Why the last prog_load() / prog_load_bank2() failed, when the file is too short; "" otherwise. */
ND_LAST_LOAD char s_last_error[256];

const char *prog_last_error(void)
{
    return s_last_error;
}

bool prog_get_last_header(PROG_Header *out)
{
    if (!s_last_prog_valid || !out)
    {
        return false;
    }
    *out = s_last_prog_header;
    return true;
}

/* Read one big-endian 16-bit word from the stream. Returns -1 on EOF. */
static int read_be16(FILE *f)
{
    int hi = fgetc(f);
    if (hi == EOF)
    {
        return -1;
    }
    int lo = fgetc(f);
    if (lo == EOF)
    {
        return -1;
    }
    return ((hi & 0xFF) << 8) | (lo & 0xFF);
}

/* Load one bank's image: (last-first)+1 words from the current file position
 * into physical memory starting at word address phys_base + 'first'. Bank 1 uses
 * phys_base 0 (physical = virtual, as this loader always did); Bank 2 uses the
 * physical area its alternative page table maps (prog_load_bank2). Returns the
 * number of words loaded, or -1 on a short/truncated read. */
static int load_bank(FILE *f, uint32_t phys_base, uint16_t first, uint16_t last, bool verbose,
                     const char *label)
{
    int count = (int)last - (int)first + 1;
    if (count <= 0)
    {
        if (verbose)
        {
            LOG(LOG_CAT_LOADER, LOG_INFO, "  %s: no data (first=0o%o last=0o%o)", label, first,
                last);
        }
        return 0;
    }
    if (verbose)
    {
        LOG(LOG_CAT_LOADER, LOG_INFO, "  %s: loading %d words at 0o%o..0o%o", label, count, first,
            last);
    }

    for (int i = 0; i < count; i++)
    {
        int w = read_be16(f);
        if (w < 0)
        {
            LOG(LOG_CAT_LOADER, LOG_INFO, "PROG load: truncated %s (got %d of %d words)\n", label,
                i, count);
            snprintf(s_last_error, sizeof s_last_error,
                     "%s needs words %06oB to %06oB; the file ends at word %06oB, %d words short. "
                     "SINTRAN III loads whole pages, so the words come from the disc page after "
                     "the end of the file; a file copied off the disc by its length has not got them",
                     label, (unsigned)first, (unsigned)last, (unsigned)(uint16_t)(first + i),
                     count - i);
            return -1;
        }
        uint16_t addr = (uint16_t)(first + i);
        if (g_disasm && phys_base == 0)
        {
            disasm_addword(addr, (uint16_t)w); /* the disassembler knows one address space */
        }
        /* Written as SINTRAN brings a program in, by disc DMA into memory: a CPU write to
         * 177400B..177777B with paging off (the shell loads right after cpu_reset) would go to
         * the page-table shadow memory instead, and a program whose last page holds code
         * (MAC-1415C and FMAC-1408D start at 177777B) would lose that page. */
        mms_dma_write_physical_memory((int)(phys_base + addr), (uint16_t)w);
    }
    return count;
}

/* Whether a bank that starts at file byte data_offset and holds words first..last needs a page
 * past the file's last page (pages of 1K words, 2048 bytes). SINTRAN reads a :PROG by whole pages,
 * so the file's own pages end at its length rounded up to a page; a page past that is error 22B,
 * NO SUCH PAGE (ndmonlib mon_file_table.c, the page check of the file transfer). Returns 1 when a
 * page is missing, 0 when every page is on the file (a file that ends inside its own last page is
 * the words-short case of load_bank), -1 when the length cannot be found. Leaves the stream at
 * its end: the caller seeks to the bank's data next. */
static int bank_needs_page_past_file(FILE *f, long data_offset, uint16_t first, uint16_t last)
{
    if (last < first)
    {
        return 0;
    }
    if (fseek(f, 0, SEEK_END) != 0)
    {
        return -1;
    }
    const long file_bytes = ftell(f);
    if (file_bytes < 0)
    {
        return -1;
    }
    const long need_bytes = data_offset + 2L * ((long)last - (long)first + 1L);
    const long page_end = (file_bytes + 0x7FFL) & ~0x7FFL;
    return page_end < need_bytes ? 1 : 0;
}

/* Read header words 0..6 from the current position (file offset 0) into *hdr (word 6 only
 * decides whether there is a Bank 2).
 * Returns false on a short file. */
static bool read_header(FILE *f, PROG_Header *hdr)
{
    int w[7];
    for (int i = 0; i < 7; i++)
    {
        w[i] = read_be16(f);
        if (w[i] < 0)
        {
            return false;
        }
    }
    hdr->startAddress = (uint16_t)w[0];
    hdr->restartAddress = (uint16_t)w[1];
    hdr->firstBank1 = (uint16_t)w[2];
    hdr->lastBank1 = (uint16_t)w[3];
    hdr->firstBank2 = (uint16_t)w[4];
    hdr->lastBank2 = (uint16_t)w[5];
    /* SINTRAN III's rule (header comment above): a Bank 2 only when Last Bank 2 >= First
     * Bank 2 (unsigned; the 1-bank sentinel FFFF/0000 is one case of it) and word 6 is 0. */
    hdr->twoBank = (hdr->lastBank2 >= hdr->firstBank2) && (w[6] == 0);
    return true;
}

/*
 * Load a :PROG file. On success returns the program start address (>= 0);
 * returns -1 on any error. Fills the last-header cache (GetLastPROGHeader()).
 * Only Bank 1 is written (physical = virtual); a caller that maps an alternative
 * page table for Bank 2 calls prog_load_bank2() next.
 */
int prog_load(const char *filename, bool verbose)
{
    s_last_error[0] = '\0';
    const char *why = "";
    FILE *f = ndlib_open_image(filename, &why);
    if (!f)
    {
        LOG(LOG_CAT_LOADER, LOG_ERROR, "Failed to open PROG file '%s': %s\n", filename, why);
        return -1;
    }

    /* --- Header --- */
    PROG_Header hdr;
    if (!read_header(f, &hdr))
    {
        LOG(LOG_CAT_LOADER, LOG_INFO, "PROG load: header too short in '%s'\n", filename);
        fclose(f);
        return -1;
    }

    /* SINTRAN III refuses a file whose bank 1 ends below its first word (header word 3 below
     * word 2, unsigned) with error 325B, before anything is loaded: L07 resident 013667B
     * (LDD ,X 2 / SKP IF DD MGRE SA, else JMP 013766B: LDA 014027B = 325B). Lane 2 (lane B,
     * 2026-12-22, nd-lang ue-installer-commands-lane2-2026-12-21.md section 5.46): headers
     * 0,0,177777,0 and 0,0,5,4 gave WRONG FORMAT IN FILE. An all-zero header is bank 1 0..0, one
     * word, and is no error; an empty bank 2 is never one (twoBank false). */
    if (hdr.lastBank1 < hdr.firstBank1)
    {
        LOG(LOG_CAT_LOADER, LOG_INFO, "PROG load: bank 1 0o%o..0o%o ends below its start in '%s'\n",
            hdr.firstBank1, hdr.lastBank1, filename);
        snprintf(s_last_error, sizeof s_last_error, "%s", PROG_WRONG_FORMAT_TEXT);
        fclose(f);
        return PROG_WRONG_FORMAT;
    }

    if (verbose)
    {
        LOG(LOG_CAT_LOADER, LOG_INFO, "PROG load OK\n");
        LOG(LOG_CAT_LOADER, LOG_INFO, "--- :PROG Header ---\n");
        LOG(LOG_CAT_LOADER, LOG_INFO, "Start:   0o%06o\n", hdr.startAddress);
        LOG(LOG_CAT_LOADER, LOG_INFO, "Restart: 0o%06o\n", hdr.restartAddress);
        LOG(LOG_CAT_LOADER, LOG_INFO, "Bank1:   0o%06o..0o%06o\n", hdr.firstBank1, hdr.lastBank1);
        if (hdr.twoBank)
        {
            LOG(LOG_CAT_LOADER, LOG_INFO, "Bank2:   0o%06o..0o%06o (alt page table)\n",
                hdr.firstBank2, hdr.lastBank2);
        }
        else
        {
            LOG(LOG_CAT_LOADER, LOG_INFO, "Bank2:   (none - 1-bank program)\n");
        }
    }

    /* A Bank 1 that needs a page past the file's last page: SINTRAN III gives NO SUCH PAGE (22B)
     * and the user is at "@" again. Measured on lane 2 (SINTRAN III VSX/500 L on nd100x, MON lane
     * low boot 591, 2026-12-27): (EMULATOR)AIM:PROG from cv/BD.IMG, 8320 bytes (5 pages), header
     * bank 1 000000B..025260B (needs 11 pages), put on as (SYSTEM)AIM:PROG; typing AIM printed
     * NO SUCH PAGE and "@" came back at once. Not measured: whether SINTRAN wrote the pages that
     * are on the file into memory before the error (nothing runs either way); nothing is written
     * here. A file that ends inside its own last page still gets the words-short text of
     * load_bank. */
    const int past = bank_needs_page_past_file(f, PROG_HEADER_BYTES, hdr.firstBank1, hdr.lastBank1);
    if (past < 0)
    {
        LOG(LOG_CAT_LOADER, LOG_ERROR, "PROG load: cannot find the length of '%s'\n", filename);
        fclose(f);
        return -1;
    }
    if (past > 0)
    {
        LOG(LOG_CAT_LOADER, LOG_INFO,
            "PROG load: '%s' asks for Bank 1 %06o..%06o, a page past the file's last page: "
            "NO SUCH PAGE (SINTRAN error 22B)\n",
            filename, (unsigned)hdr.firstBank1, (unsigned)hdr.lastBank1);
        snprintf(s_last_error, sizeof s_last_error, "%s", PROG_NO_SUCH_PAGE_TEXT);
        fclose(f);
        return PROG_NO_SUCH_PAGE;
    }

    /* --- Bank 1 data at file offset 512 --- */
    if (fseek(f, PROG_HEADER_BYTES, SEEK_SET) != 0)
    {
        LOG(LOG_CAT_LOADER, LOG_ERROR, "PROG load: cannot seek to Bank 1 data\n");
        fclose(f);
        return -1;
    }
    if (load_bank(f, 0, hdr.firstBank1, hdr.lastBank1, verbose, "Bank1") < 0)
    {
        fclose(f);
        return -1;
    }

    if (hdr.twoBank)
    {
        /* Bank 2 belongs behind the ALTERNATIVE page table. It is not written here,
         * because this path keeps physical = virtual and Bank 2 would land on top of
         * Bank 1. prog_load_bank2() writes it into the physical area a caller maps
         * for that table (the shell does, nd100x_shell.c). */
        LOG(LOG_CAT_LOADER, LOG_INFO,
            "PROG load: 2-bank :PROG, Bank 1 loaded; Bank 2 goes behind the alternative "
            "page table (prog_load_bank2).\n");
    }

    s_last_prog_header = hdr;
    s_last_prog_valid = true;

    fclose(f);
    return (int)hdr.startAddress;
}

/*
 * Load Bank 2 of a 2-bank :PROG into physical memory at phys_base + firstBank2 ..
 * phys_base + lastBank2, from file offset 0x20200 (no header there, see the layout at
 * the top). The caller maps virtual page n of the alternative page table onto physical
 * page (phys_base >> 10) + n. Returns the number of words written, 0 for a 1-bank
 * file, PROG_BANK2_NOT_ON_FILE when a page Bank 2 needs is past the file's last page (nothing
 * written; prog_last_error() gives SINTRAN's warning 310B), -1 on an error (open, short
 * header, seek, truncated bank).
 */
int prog_load_bank2(const char *filename, uint32_t phys_base, bool verbose)
{
    s_last_error[0] = '\0';
    const char *why = "";
    FILE *f = ndlib_open_image(filename, &why);
    if (!f)
    {
        LOG(LOG_CAT_LOADER, LOG_ERROR, "Failed to open PROG file '%s': %s\n", filename, why);
        return -1;
    }
    PROG_Header hdr;
    if (!read_header(f, &hdr))
    {
        LOG(LOG_CAT_LOADER, LOG_INFO, "PROG load: header too short in '%s'\n", filename);
        fclose(f);
        return -1;
    }
    if (!hdr.twoBank)
    {
        fclose(f);
        return 0;
    }
    /* No page of Bank 2 on the file. SINTRAN III VSX/500 L, resident code after the header
     * tests above: 013723B..013733B ask for the Bank 2 pages (JPL I to the transfer), and on an
     * error return 013766B..013774B compare the error with 22B (NO SUCH PAGE); when equal they
     * load 310B and give MON 64B at 013721B, "WARNING; NO SUCH PAGE IN DATA BANK, PROGRAM STARTS
     * AS 1-BANK" (SINTRAN's error text 310B), and go on at 013742B, where a file with no Bank 2
     * goes on too. Read from the code. The page that holds the first Bank 2 word is page 64
     * (bytes 0x20000..0x207FF, the word at 0x20200).
     * A Bank 2 cut in the middle gets the same warning. Measured on lane 2 (SINTRAN III VSX/500 L
     * on nd100x, 2026-12-13, sintranx BUGS S85 round 14): INST-ENCRYPT-A01:PROG, 149504 bytes
     * (73 whole pages), Bank 2 000000B..062652B (needs bytes to 0x2CD56): SINTRAN printed
     * "WARNING; NO SUCH PAGE IN DATA BANK, PROGRAM STARTS AS 1-BANK" and ran it (ESCAPE gave
     * USER BREAK AT 145B). So a Bank 2 that needs a page past the file's last page is not loaded
     * and the program starts as a 1-bank program. Not measured: whether SINTRAN reads the Bank 2
     * pages that are on the file before it gives the warning; with 1 bank they are not mapped,
     * so nothing is written here. A file that ends inside its own last page (copied off its disc
     * by its length, not by its pages) still falls to load_bank below and is refused with the
     * words-short text. */
    const int past =
        bank_needs_page_past_file(f, PROG_BANK2_DATA_OFFSET, hdr.firstBank2, hdr.lastBank2);
    if (past < 0)
    {
        LOG(LOG_CAT_LOADER, LOG_ERROR, "PROG load: cannot find the length of '%s'\n", filename);
        fclose(f);
        return -1;
    }
    if (past > 0)
    {
        LOG(LOG_CAT_LOADER, LOG_INFO,
            "PROG load: '%s' asks for Bank 2 %06o..%06o, a page past the file's last page: "
            "started as a 1-bank program (SINTRAN error 310B)\n",
            filename, (unsigned)hdr.firstBank2, (unsigned)hdr.lastBank2);
        snprintf(s_last_error, sizeof s_last_error, "%s", PROG_BANK2_NOT_ON_FILE_TEXT);
        fclose(f);
        return PROG_BANK2_NOT_ON_FILE;
    }
    if (fseek(f, PROG_BANK2_DATA_OFFSET, SEEK_SET) != 0)
    {
        LOG(LOG_CAT_LOADER, LOG_ERROR, "PROG load: cannot seek to Bank 2 data\n");
        fclose(f);
        return -1;
    }
    int n = load_bank(f, phys_base, hdr.firstBank2, hdr.lastBank2, verbose, "Bank2");
    fclose(f);
    return n;
}
