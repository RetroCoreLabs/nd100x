/*
 * cpu_mms.c - Memory management (MMS1/MMS2): page tables, page faults, physical memory access.
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Copyright (c) 2025 Ronny Hansen
 *
 * This file is originated from the nd100x project and the RetroCore project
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


#include <assert.h>
#include <string.h>

#include "cpu_types.h"
#include "cpu_protos.h"
#include "../ndlib/log.h"
#include "cpu_recorder.h"

// Global MMS type variable definition
MMSType g_mms_type = MMS2;    // Change this to force MMS type to 1 or 2

/* --ring-at-pf=N: dump the CPU instruction ring at the N'th page fault (0 = off). */
static long s_ring_at_pf = 0;

/**
 * @brief Set the page fault at which to dump the instruction ring (--ring-at-pf).
 * @param n Page-fault number counted from 1; 0 turns the dump off.
 */
void mms_cpu_set_ring_at_pf(int64_t n)
{
    s_ring_at_pf = n > 0 ? n : 0;
}


// Create and initialize PagingTables
// MUST!!!! to be called before using the PagingTables
bool mms_create_paging_tables(void)
{
    g_paging_tables.mmsType = g_mms_type;

    // Allocate shadow RAM based on MMS type
    if (g_mms_type == MMS1)
    {
        g_paging_tables.shadowRamSize = 512; // 4 page tables = 2 x 64 bit * 4 = 512 Words
        g_paging_tables.shadowRamAddress = SHADOW_RAM_EXTENDED_MODE_4PT;
    }
    else
    {
        g_paging_tables.shadowRamSize = 2048; // 16 page tables = 16 x 64 bit * 4 = 2048 Words
        g_paging_tables.shadowRamAddress = SHADOW_RAM_EXTENDED_MODE_16PT;
    }

    g_paging_tables.shadowRam = (uint16_t *)calloc(g_paging_tables.shadowRamSize, sizeof(uint16_t));
    if (!g_paging_tables.shadowRam)
    {
        LOG(LOG_CAT_MMS, LOG_ERROR, "Failed to allocate shadow RAM");
        return false;
    }

    g_paging_tables.isInitialized = 1;
    return true;
}


// Helper functions
static uint32_t convert_from_16_bit_pte(uint16_t value)
{
    uint32_t pte = ((uint32_t)(value & 0xFE00) << 16) | (uint32_t)(value & 0x01FF);
    return pte;
}

static uint16_t convert_to_16_bit_pte(uint32_t page_table_entry)
{
    uint16_t res =
        (uint16_t)(((page_table_entry & 0xFE000000) >> 16) | (page_table_entry & 0x000001FF));
    return res;
}


// Page-table index of a shadow-RAM address (used by the mms trace output)
static uint32_t calc_page_table_address(uint32_t address)
{
    uint32_t page_table_address;
    if (STS_EXTENDED_ADDRESSING_IS_SET)
    {
        // Extended, check if we have MM-1 or MM-II
        if (g_paging_tables.mmsType == MMS1)
        {
            // 4 page tables start at 177000 (0xFE00)
            page_table_address = ((address - SHADOW_RAM_EXTENDED_MODE_4PT) & 0x1FF) >> 1;
        }
        else
        {
            // 16 page tables start at 174000 (0xF800)
            page_table_address = ((address - SHADOW_RAM_EXTENDED_MODE_16PT) & 0x7FF) >> 1;
        }
    }
    else
    {
        // Normal mode, 4 page tables, all start at 177400 (FF00)
        page_table_address = (address & 0x00ff);
    }
    return page_table_address;
}

// Clean up PagingTables
void mms_destroy_paging_tables(void)
{
    if (g_paging_tables.shadowRam)
    {
        free(g_paging_tables.shadowRam);
        g_paging_tables.shadowRam = NULL; /* a second destroy must not free it again */
    }
    g_paging_tables.isInitialized = 0;
}


// Calculate offset into ShadowRam array
uint16_t mms_get_pt_shadow_address(uint32_t page_table, uint32_t vpn, PageTableMode ptm)
{
    uint32_t offset = 0;

    if (STS_EXTENDED_ADDRESSING_IS_SET)
    {
        // EXTENDED MODE
        switch (ptm)
        {
        case Four:
            offset = SHADOW_RAM_EXTENDED_MODE_4PT - g_paging_tables.shadowRamAddress;
            break;
        case Sixteen: // ONLY for MMS2
            offset = SHADOW_RAM_EXTENDED_MODE_16PT - g_paging_tables.shadowRamAddress;
            break;
        default:
            break;
        }
    }
    else
    {
        // Normal mode
        offset = SHADOW_RAM_NORMAL_MODE_4PT - g_paging_tables.shadowRamAddress;
    }

    uint32_t page_table_address = (page_table << 6) | vpn;
    if (STS_EXTENDED_ADDRESSING_IS_SET)
    {
        // Extended mode, PTe is stored in 2x 16 bits memory addresses
        page_table_address = page_table_address << 1; // left shift1 == *2
    }
    page_table_address += offset;

    return (uint16_t)page_table_address;
}

// Write to page tables
void mms_write(uint32_t address, uint16_t value)
{
    if (!g_paging_tables.shadowRam)
    {
        return;
    }
    if ((address < g_paging_tables.shadowRamAddress) || (address > 0xFFFF))
    {
        return;
    }

    uint32_t offset = address - g_paging_tables.shadowRamAddress;


    g_paging_tables.shadowRam[offset] = value;

    if (ND100X_HOT_TRACE && Log_IsEnabled(LOG_CAT_MMS, LOG_TRACE))
    {
        uint32_t page_table_entry;
        uint32_t page_table_address = calc_page_table_address(address);
        uint32_t page_table = page_table_address >> 6;

        if (!STS_EXTENDED_ADDRESSING_IS_SET)
        {
            page_table_entry = convert_from_16_bit_pte(value);
        }
        else
        {
            if ((address & 0x01) == 0)
            {
                // Even address
                page_table_entry = ((uint32_t)value << 16) | g_paging_tables.shadowRam[offset + 1];
            }
            else
            {
                // Odd address
                page_table_entry = ((uint32_t)g_paging_tables.shadowRam[offset - 1] << 16) | value;
            }
        }
        log_write(LOG_CAT_MMS, LOG_TRACE, "PT W A=%o PT=%d VPN=%d SEXI=%d V=%o => 0x%08X (%s)\n",
                  address, page_table, page_table_address & 0x3F, STS_EXTENDED_ADDRESSING_IS_SET,
                  value, page_table_entry, mms_get_page_table_entry_debug_info(page_table_entry));
    }
}

// Read from shadow mem/pagetables
uint16_t mms_read(uint32_t address)
{
    if (!g_paging_tables.shadowRam)
    {
        return 0;
    }
    if ((address < g_paging_tables.shadowRamAddress) || (address > 0xFFFF))
    {
        return 0;
    }

    uint32_t offset = address - g_paging_tables.shadowRamAddress;
    uint16_t res = g_paging_tables.shadowRam[offset];

    return res;
}

// Get page table entry
uint32_t mms_get_page_table_entry(uint32_t page_table, uint32_t vpn, PageTableMode ptm)
{
    if (!g_paging_tables.shadowRam)
    {
        return 0;
    }
    if (page_table >= 16)
    {
        return 0;
    }

    uint32_t p_te = 0;
    int page_table_address = mms_get_pt_shadow_address(page_table, vpn, ptm);

    if (STS_EXTENDED_ADDRESSING_IS_SET)
    {
        p_te = ((uint32_t)g_paging_tables.shadowRam[page_table_address] << 16) |
               g_paging_tables.shadowRam[page_table_address + 1];
    }
    else
    {
        if (page_table <= 3)
        {
            p_te = convert_from_16_bit_pte(g_paging_tables.shadowRam[page_table_address]);
        }
    }

    return p_te;
}

// Get page table entry for debugger/inspector use.
//
// GetPageTableEntry() checks STS_EXTENDED_ADDRESSING_IS_SET to decide shadow RAM
// format. STS_EXTENDED_ADDRESSING_IS_SET reflects the SEXI flag of the currently
// executing interrupt level, so when SEXI is off, PT 4-15 return 0. This is
// correct for normal CPU operation.
//
// The JS debugger however needs to read any page table at any time, including
// DPIT (PT#7) for SINTRAN kernel inspection. When the CPU is paused, the
// current level may not have SEXI set, even though SINTRAN loaded entries
// into PT 4-15 while running at a level with SEXI enabled. The shadow RAM
// content is still valid - the hardware format (MMS1=4PT/16-bit vs
// MMS2=16PT/32-bit) is fixed and does not depend on the runtime SEXI state.
//
// This function uses mmsType instead of STS_EXTENDED_ADDRESSING_IS_SET so the debugger can always
// read all page tables regardless of which level happens to be active.
uint32_t mms_get_page_table_entry_for_debugger(uint32_t page_table, uint32_t vpn, PageTableMode ptm)
{
    (void)ptm;
    if (!g_paging_tables.shadowRam)
    {
        return 0;
    }
    if (page_table >= 16)
    {
        return 0;
    }

    uint32_t p_te = 0;

    if (g_mms_type == MMS2)
    {
        // MMS2 hardware: always 32-bit PTEs in extended 16PT area
        uint32_t offset = SHADOW_RAM_EXTENDED_MODE_16PT - g_paging_tables.shadowRamAddress;
        uint32_t page_table_address = ((page_table << 6) | vpn) << 1;
        page_table_address += offset;
        p_te = ((uint32_t)g_paging_tables.shadowRam[page_table_address] << 16) |
               g_paging_tables.shadowRam[page_table_address + 1];
    }
    else
    {
        // MMS1 hardware: only 4 page tables, 16-bit PTEs
        if (page_table <= 3)
        {
            uint32_t offset = SHADOW_RAM_NORMAL_MODE_4PT - g_paging_tables.shadowRamAddress;
            uint32_t page_table_address = (page_table << 6) | vpn;
            page_table_address += offset;
            p_te = convert_from_16_bit_pte(g_paging_tables.shadowRam[page_table_address]);
        }
    }

    return p_te;
}

// Update page table entry
bool mms_update_page_table_entry(uint32_t page_table, uint32_t vpn, PageTableMode ptm,
                                 uint32_t p_te)
{
    if (!g_paging_tables.shadowRam)
    {
        return false;
    }
    if (page_table >= 16)
    {
        return false;
    }

    int page_table_address = mms_get_pt_shadow_address(page_table, vpn, ptm);

    if (STS_EXTENDED_ADDRESSING_IS_SET)
    {
        g_paging_tables.shadowRam[page_table_address] = (uint16_t)(p_te >> 16);
        g_paging_tables.shadowRam[page_table_address + 1] = (uint16_t)(p_te);
    }
    else
    {
        g_paging_tables.shadowRam[page_table_address] = convert_to_16_bit_pte(p_te);
    }

    return true;
}

// Set page used flag
uint32_t mms_set_page_used(uint32_t page_table, uint32_t vpn, PageTableMode ptm, uint32_t p_te)
{
    if ((p_te & PGU_FLAG) == 0)
    {
        p_te |= PGU_FLAG;
        mms_update_page_table_entry(page_table, vpn, ptm, p_te);

        if (ND100X_HOT_TRACE && Log_IsEnabled(LOG_CAT_MMS, LOG_TRACE))
        {
            log_write(LOG_CAT_MMS, LOG_TRACE, "PageTable PGU - PT=%d VPN=%d => Entry=0x%08X (%s)",
                      page_table, vpn, p_te, mms_get_page_table_entry_debug_info(p_te));
        }
    }
    return p_te;
}

// Set page written flag
uint32_t mms_set_page_written(uint32_t page_table, uint32_t vpn, PageTableMode ptm, uint32_t p_te)
{
    if (!g_paging_tables.shadowRam)
    {
        return p_te;
    }

    if (page_table >= 16)
    {
        return p_te;
    }

    if ((p_te & WIP_FLAG) == 0)
    {
        p_te |= WIP_FLAG;
        mms_update_page_table_entry(page_table, vpn, ptm, p_te);

        if (ND100X_HOT_TRACE && Log_IsEnabled(LOG_CAT_MMS, LOG_TRACE))
        {
            log_write(LOG_CAT_MMS, LOG_TRACE, "PageTable WIP - PT=%d VPN=%d => Entry=0x%08X (%s)",
                      page_table, vpn, p_te, mms_get_page_table_entry_debug_info(p_te));
        }
    }
    return p_te;
}


// Get debug info for page table entry
const char *mms_get_page_table_entry_debug_info(uint32_t p_te)
{
    static char debug_info[256];
    debug_info[0] = '\0';

    // Map to physical page
    uint16_t ppn = 0;
    if (STS_EXTENDED_ADDRESSING_IS_SET)
    {
        // Use lower 14-bit
        ppn = (uint16_t)(p_te & 0x3FFF);
    }
    else
    {
        // "normal" mode, use only the lower 9-bits
        ppn = (uint16_t)(p_te & 0x1FF);
    }

    p_te = p_te >> 16;

    if ((p_te & 1 << 15) != 0)
    {
        snprintf(debug_info + strlen(debug_info), sizeof(debug_info) - strlen(debug_info), "%s",
                 "[WPM]");
    }
    if ((p_te & 1 << 14) != 0)
    {
        snprintf(debug_info + strlen(debug_info), sizeof(debug_info) - strlen(debug_info), "%s",
                 "[RPM]");
    }
    if ((p_te & 1 << 13) != 0)
    {
        snprintf(debug_info + strlen(debug_info), sizeof(debug_info) - strlen(debug_info), "%s",
                 "[FPM]");
    }
    if ((p_te & 1 << 12) != 0)
    {
        snprintf(debug_info + strlen(debug_info), sizeof(debug_info) - strlen(debug_info), "%s",
                 "[WIP]");
    }
    if ((p_te & 1 << 11) != 0)
    {
        snprintf(debug_info + strlen(debug_info), sizeof(debug_info) - strlen(debug_info), "%s",
                 "[PGU]");
    }

    int ring = (int)((p_te >> 9) & 0x03);
    char ring_str[8];
    snprintf(ring_str, sizeof(ring_str), "[R:%d]", ring);
    snprintf(debug_info + strlen(debug_info), sizeof(debug_info) - strlen(debug_info), "%s",
             ring_str);

    char ppn_str[16];
    snprintf(ppn_str, sizeof(ppn_str), "[PPN:0x%04X]", ppn);
    snprintf(debug_info + strlen(debug_info), sizeof(debug_info) - strlen(debug_info), "%s",
             ppn_str);

    return debug_info;
}

/* Ring 3 is the most powerful, and for ring 3 the page-table shadow memory lies over RAM: such
 * an address is not translated. The one rule for mms_map_virtual_to_physical and the recorder. */
static inline bool is_ring3_shadow(uint16_t pcr, uint32_t virtual_address)
{
    return ((pcr & 0x03u) == 3u) && mms_is_address_shadow_memory(virtual_address, false);
}

/* The page table a PCR names, with paging on: for an alternative-page-table access (use_apt)
 * with STS page-table mode set the APT field, else the PT field; 16-page-table mode (PCR bit 2,
 * MMS2 only) takes four bits, else two. *ptm says which mode. The one rule for
 * mms_map_virtual_to_physical and the recorder (mms_page_table_of_pcr). */
static inline uint32_t pcr_page_table(uint16_t pcr, bool use_apt, PageTableMode *ptm)
{
    const bool sixteen = ((pcr & (1u << 2u)) != 0) && (g_mms_type == MMS2);
    *ptm = sixteen ? Sixteen : Four;
    if ((STS_PAGE_TABLE_MODE_IS_SET) && (use_apt))
    {
        // AlternativePageTable - 16x or 4x
        return sixteen ? ((pcr >> 7u) & 0xFu) : ((pcr >> 7u) & 0x03u);
    }
    // PageTable - 16x or 4x
    return sixteen ? ((pcr >> 11u) & 0xFu) : ((pcr >> 9u) & 0x03u);
}

// Map virtual address to physical address
int mms_map_virtual_to_physical(uint32_t virtual_address, AccessMode am, bool use_apt)
{


    /* cpu_init() creates the paging tables before anything can translate an
     * address, so this is an internal invariant, not an input error. */
    assert(g_paging_tables.isInitialized);
    if (!g_paging_tables.isInitialized)
    {
        LOG(LOG_CAT_MMS, LOG_ERROR, "FATAL! PagingTables not initialized");
        return -1;
    }

    virtual_address = virtual_address & 0xFFFF; // Make sure it's no more than 16-bits
    uint32_t page_table = 0;

    // Read PCR for the current level and calculate the ring we are executing the code under
    uint16_t pcr = g_reg->reg_PCR[CURR_LEVEL];
    uint8_t ring = pcr & 0x03; // 2 lower bits of the PCR is the Ring the current level is using

    // Ring 3 is the most powerful, and for Ring 3 RAM will always be in the shadow of PageTable RAM
    if (is_ring3_shadow(pcr, virtual_address))
    {
        return (int)
            virtual_address; // Read/WritePhysical will handle the actual access to shadow memory
    }

    // If memory management is not enabled, don't use mapping (physical = virtual)
    if (!STS_PAGING_ON_IS_SET)
    {
        return (int)(virtual_address & 0xFFFF);
    }

    // Calculate VPN and DIP
    uint32_t dip = virtual_address & 0x3FF;        // lower 10 bits - Displacement
    uint32_t vpn = (virtual_address >> 10) & 0x3F; // upper 6 bits - Virtual Page number

    // Find PageTable Number and identify if we have the optional 16 page-table mode
    PageTableMode ptm = Four;
    page_table = pcr_page_table(pcr, use_apt, &ptm);

    /* no debug trace */

    // Find the PageTableEntry, PTe
    uint32_t page_table_entry = mms_get_page_table_entry(page_table, vpn, ptm);

    /* DEBUG VPN25 tracing removed - was temporary overlay debugging */

    if (ND100X_HOT_TRACE && Log_IsEnabled(LOG_CAT_MMSMAP, LOG_TRACE))
    {
        log_write(LOG_CAT_MMSMAP, LOG_TRACE,
                  "mapVirtualToPhysical - PT=%d VPN=%d => Entry=0x%08X (%s)", page_table, vpn,
                  page_table_entry, mms_get_page_table_entry_debug_info(page_table_entry));
    }

    // Check for page protection
    if (!mms_check_page_protection(vpn, page_table, page_table_entry, am, virtual_address))
    {
        // We should never get here, but added a return statement anyway! (Will end
        // up here if interrupts are disabled?)
        return -1;
    }

    uint8_t page_table_ring = (page_table_entry >> 25) & 0x03;

#ifdef _DEGRADE_
    if ((am & FETCH) && (page_table_ring < ring) && (ring == 3))
    {
        if (ND100X_HOT_TRACE && Log_IsEnabled(LOG_CAT_MMS, LOG_TRACE))
        {
            static int degrade_count = 0;
            if (degrade_count < 10)
            {
                log_write(LOG_CAT_MMS, LOG_TRACE,
                          "DEGRADE: PIL=%d PC=%06o PT=%d VPN=%d ptRing=%d ring=%d->%d PTe=0x%08X",
                          CURR_LEVEL, gPC, page_table, vpn, page_table_ring, ring, page_table_ring,
                          page_table_entry);
            }
            degrade_count++;
        }
        ring = page_table_ring;
        g_reg->reg_PCR[CURR_LEVEL] = (g_reg->reg_PCR[CURR_LEVEL] & 0xFFFC) | ring;
    }
#endif

    // Check for Ring Protection
    // INFO: For the ND CPU Ring 3 is most powerfull, ring 0 least powerfull.
    // If the current level has a "ring level" that is smaller than the ring level
    // on the page, generate a fault
    //
    // The ring bits of the appropriate PCR are compared with the ring bits of the
    // appropriate page table entry.
    // The PCR ring bits should always be greater than or equal to the PT ring bits.
    // If not, an internal interrupt (MPV) will be generated.

    if (ring < page_table_ring)
    {
        if (ND100X_HOT_TRACE && Log_IsEnabled(LOG_CAT_MMS, LOG_TRACE))
        {
            static int ring_mpv = 0;
            if (ring_mpv < 5)
            {
                uint16_t pcr_now = g_reg->reg_PCR[CURR_LEVEL];
                log_write(LOG_CAT_MMS, LOG_TRACE,
                          "RING_MPV: PT=%d VPN=%d ring=%d ptRing=%d PCR=0%06o PCR_ring=%d PIL=%d "
                          "VA=%06o am=%d",
                          page_table, vpn, ring, page_table_ring, pcr_now, pcr_now & 3, CURR_LEVEL,
                          virtual_address, am);
            }
            ring_mpv++;
        }
        mms_update_pgs(page_table, vpn, am, false);
        if (ND100X_HOT_TRACE && Log_IsEnabled(LOG_CAT_MMS, LOG_TRACE))
        {
            log_write(LOG_CAT_MMS, LOG_TRACE,
                      "[%d] Ring Protection Violation. Ring=%d PTRing=%d Accessmode=%d PGS=%06o "
                      "PT=%d VPN=%d PTe=0x%08X",
                      CURR_LEVEL, ring, page_table_ring, am, g_reg->reg_PGS, page_table, vpn,
                      page_table_entry);
        }
        mms_handle_mpv(virtual_address);
        return -1;
    }

    // Map to physical page
    uint16_t ppn = 0;
    if (STS_EXTENDED_ADDRESSING_IS_SET)
    {
        // Use lower 14-bit
        ppn = (uint16_t)(page_table_entry & 0x3FFF);
    }
    else
    {
        // "normal" mode, use only the lower 9-bits
        ppn = (uint16_t)(page_table_entry & 0x1FF);
    }

    // Calculate physical address (24-bit bus)
    int physical_address = ((ppn << 10) | dip) & 0xFFFFFF;

    /*
     * Check if memory is out of range.
     *
     * OUT OF RANGE MEANS NOTHING ON THE BUS ANSWERS THIS PHYSICAL ADDRESS - it does
     * NOT mean "past installed local RAM". An MPM-5 window shared with an ND-5000
     * sits ABOVE local RAM (mfbus_bridge.c registers it at ND-100 page 4100B by
     * default) and is real memory, so a translated access into it must not trap.
     *
     * A plain `>= g_nd_memsize` test here raised MOR for every MMU-mapped access
     * into that window, while the PHYSICAL read/write paths further down already
     * honoured the bank table. EXAM/DEPO and DMA therefore reached the shared pool
     * (which is why the ND TPE diagnostic reported 12 MB) but SINTRAN could not:
     * its OPPSTART bank-sizing probe reads each candidate page THROUGH the page
     * table and treats a non-zero IIC as "page absent". Measured 29-SEP-2026 with
     * the SINTRAN III VSX/500 L pack: at the probe for page 4100B the read-back
     * returned 0 and TRA IIC returned 9 (MOR), so the shared window was never
     * recorded, the scan's highest-found page stayed at 3777B, that value was
     * written back over ENDPAGE, and X5GBUFF then rejected every ND-500 memory
     * part above page 2047 with "No memory available for ND-500(0) buffers".
     *
     * Ported from RetroCore, which asks the bus whether the address is MAPPED
     * rather than comparing it against a RAM size:
     * Emulated.HW/ND/CPU/ND100/CpuND100.MMS.cs:262-278 and
     * Emulated.HW/Common/Chips/SystemBus.cs:1090-1113. mms_memory_bank_lookup() is
     * this emulator's equivalent mapping table, and installed local RAM is itself
     * registered as a bank covering [0, g_nd_memsize) in mms_memory_banks_init(),
     * so on a machine with no shared window this is the same test as before.
     */
    if (mms_memory_bank_lookup((uint32_t)physical_address) == NULL)
    {
        mms_update_pgs(page_table, vpn, am, false);
        mms_handle_memory_out_of_range(physical_address);
        return -1;
    }

    // Mark page used
    page_table_entry = mms_set_page_used(page_table, vpn, ptm, page_table_entry);
    if (am == WRITE)
    {
        // Mark page as "written to"
        page_table_entry = mms_set_page_written(page_table, vpn, ptm, page_table_entry);
    }

    // ECC Memory Parity is checked on the PHYSICAL read/write path
    // (ReadPhysicalMemory / WritePhysicalMemoryWM), NOT here - so it also covers
    // EXAM/DEPO physical accesses that never go through mapVirtualToPhysical.
    // See GetPhysicalMemoryType / nd_ecc_write_latch / nd_ecc_read_detect below.

    if (ND100X_HOT_TRACE && Log_IsEnabled(LOG_CAT_MMS, LOG_TRACE) && physical_address == 0)
    {
        log_write(LOG_CAT_MMS, LOG_TRACE,
                  "mapVirtualToPhysical - PT=%d VPN=%d => Entry=0x%08X (%s)", page_table, vpn,
                  page_table_entry, mms_get_page_table_entry_debug_info(page_table_entry));
    }
    return (int)physical_address;
}

// Update PGS (Page Status) register
void mms_update_pgs(uint32_t page_table, uint32_t vpn, AccessMode am, bool permit_violation)
{
    uint16_t tmp_pgs = (page_table << 6) | vpn;

    // Permit violation (read, write, fetch protect system)
    if (permit_violation)
    {
        tmp_pgs |= (1 << 14);
    }


    if (am & FETCH)
    {
        if (am & READ)
        {
            // READ_FETCH - Indirect read during effective address calculation
        }
        else
        {
            tmp_pgs |= (1 << 15);
        }
    }

    cpu_set_pgs(tmp_pgs);
}

// Check page protection
/* Page-fault diagnostics for checkPageProtection(): the one-shot ring dump
 * (--ring-at-pf) and the --trace-nd110 line. Both are off by default. */
static void page_fault_diag(uint32_t vpn, uint32_t page_table, uint32_t page_table_entry,
                            AccessMode am, uint32_t virtual_address)
{
    /*
     * DIAG (--ring-at-pf=<n>): one-shot CPU instruction ring dump at the n'th
     * page fault, so we can see the SINTRAN page-fault handler path that leads back into
     * the ENPT/CLPT swap loop without ever mapping the demanded page.
     */
    {
        static long pf_calls = 0;

        if (s_ring_at_pf > 0 && ++pf_calls == s_ring_at_pf)
        {
            cpu_ring_dump();
        }
    }

    /* DIAG (--trace-nd110): correlate page faults with the ENPT/CLPT swap loop. */
    if (g_nd110_trace_fp != NULL)
    {
        fprintf(g_nd110_trace_fp,
                "  PF   VA=%06o PT=%d vpn=%d PTe=0x%08X am=%d APT=%d PIL=%d PC=%06o\n",
                virtual_address, page_table, vpn, (uint32_t)page_table_entry, am, gUseAPT ? 1 : 0,
                CURR_LEVEL, gPC);
        fflush(g_nd110_trace_fp);
    }
}

bool mms_check_page_protection(uint32_t vpn, uint32_t page_table, uint32_t page_table_entry,
                               AccessMode am, uint32_t virtual_address)
{
    // Unsigned 32-bit: a PTE is 32 bits, and 1L << 31 overflowed a 32-bit long on wasm.
    uint32_t access_bits = 0;
    uint32_t pf_mask = UINT32_C(7) << 29;

    if (am & READ)
    {
        access_bits |= UINT32_C(1) << 30; // RPM(Read Permit bit)
    }
    if (am & WRITE)
    {
        access_bits |= UINT32_C(1) << 31; // WPM (Write Permit bit)
    }
    if (am & FETCH)
    {
        access_bits |= UINT32_C(1) << 29; // FPM (Fetch Permit bit)
    }

    // Check if page is in memory
    // Page 89 (Chapter 3) in ND-110 Functional Description
    // If the combination of WPM, RPM and FPM are all zero, this is interpreted as
    // page not in memory and will generate an internal interrupt as page fault
    if ((page_table_entry & pf_mask) == 0)
    {
        // ---------------------------------------------------------------
        // DO NOT CHANGE THE PM ARGUMENT BELOW (true). VALIDATED AGAINST
        // REAL HARDWARE BEHAVIOUR BY THE ND PAGING DIAGNOSTIC (TPE).
        // ---------------------------------------------------------------
        // PGS bit 14 (PM - Permit violation) is TRUE here, even though the page
        // is NOT present (WPM, RPM and FPM all zero). That looks wrong by pure
        // reasoning - there are no permissions to violate on an absent page -
        // but it is what the hardware does, so the reasoning is what is wrong.
        //
        // Evidence (14-JUL-2026): ND paging diagnostic TPE, test 6 (PAGE FAULT
        // interrupt), Extended mode, PIT entry 002000B/000054B (PTe 0x0400002C).
        // With PM=true  -> tests 1-11 all pass.
        // With PM=false -> test 6 aborts, reporting "Ring violation instead of
        //                  permit violation" on every P-relative/indirect
        //                  access, because the diagnostic decodes PM=0 as a
        //                  ring violation.
        //
        // History: commit e57c6a5 (16-MAR-2026) set this to false, citing
        // ND-60.062.01 p.25 and a BSD kernel need to tell "page not mapped"
        // from "access denied" via PGS. That broke test 6 and was reverted.
        // If BSD needs to distinguish the two cases, use the interrupt code,
        // NOT this bit: not-present raises IIC=3 (PF, called just below),
        // access-denied raises IIC=2 (MPV, in the branch further down).
        // Re-check against TPE test 6 before touching this line again.

        page_fault_diag(vpn, page_table, page_table_entry, am, virtual_address);

        mms_update_pgs(page_table, vpn, am, true);
        mms_handle_pf(virtual_address);
        return false;
    }

    // Check access permissions
    // The page IS present (at least one of WPM/RPM/FPM is set), but the
    // specific access mode requested is not permitted by the page table entry.
    // This IS a genuine permit violation, so PM=1 is correct here.
    // Triggers IIC=2 (memory protection violation).
    if ((page_table_entry & access_bits) == 0)
    {
        /* DIAG (--trace-nd110): correlate permit violations with the ENPT/CLPT swap loop. */
        if (g_nd110_trace_fp != NULL)
        {
            fprintf(
                g_nd110_trace_fp,
                "  MPV  VA=%06o PT=%d VPN=%d PTe=0x%08X need=0x%08lX am=%d APT=%d PIL=%d PC=%06o\n",
                virtual_address, page_table, vpn, (uint32_t)page_table_entry,
                (unsigned long)access_bits, am, gUseAPT ? 1 : 0, CURR_LEVEL, gPC);
            fflush(g_nd110_trace_fp);
        }
        mms_update_pgs(page_table, vpn, am, true);
        mms_handle_mpv(virtual_address);
        return false;
    }

    return true;
}

/*
 * MON 33B AltPageTable and MON 34B NormalPageTable for a program run without SINTRAN
 * (shell mode). Both change only the CPU's own page-table registers of the current level.
 *
 * MON 33B, SINTRAN III Monitor Calls ND-860228.2 page 76: "Background programs will get page
 * table 2. The parameter is ignored." and "This monitor call sets bit 0 in the status register
 * to 1." So: APT field of the PCR = 2. Status bit 0 (PTM) is NOT set, against the manual's text:
 * measured on lane 2 (SINTRAN III VSX/500 L on nd100x, nd-lang probes P33A and P33B and PED-ENG-J,
 * docs/measurements/lane-c-round5-2026-12-14.md), a background program stopped by the debugger at
 * the word after its MON 33B had PCR 004404B (APT 2) and status bit 0 still 0. A program that
 * wants its data through the alternative table sets the bit itself (PLANC-100-C: BSET SSPTM).
 * MON 34B, same manual (NormalPageTable): "Sets the alternative page table equal to the
 * normal page table. All memory addresses are mapped through the normal page table after this
 * monitor call." So: APT field = PT field. Status bit 0 is not named by the manual for 34B
 * and is left as it is; the carved ALTOF body (NDInsight mon-analysis 34B-NormalPageTable)
 * writes the PCR only.
 * The PCR fields are the 4-table layout used by machine_prog_map_two_bank (machine.c) (PT bits 10:9,
 * APT bits 8:7, ND-100 FD ND-06.015.02 3.3.2).
 * The registers are not changed here, as on lane 2 (MON lane low, 2026-12-22, nd-lang
 * docs/measurements/moncall-33b-34b-ped-lane2-2026-12-22.md): PED-ENG-J stopped by the debugger before
 * and after its MON 34B (word 4) and MON 33B (word 6) kept A, D, T, X, B, L and the status word; 34B
 * left PCR 004204B as it was (the alternative table already the normal one), 33B made it 004404B; both
 * came back at P+1. Lane 2's PCR words are in another layout than the 4-table one used here (its PCR
 * has bit 2 set, the 16-page-table form; where its fields sit was not checked in the manual), so the
 * numbers are not compared, only that 34B changed nothing and 33B changed the alternative table.
 * Not measured: 34B with status bit 0 set before it.
 */
void mms_alt_page_table(bool on)
{
    uint16_t pcr = g_reg->reg_PCR[CURR_LEVEL];
    uint16_t pt = (uint16_t)((pcr >> 9) & 0x3u);
    uint16_t apt = on ? 2u : pt;
    g_reg->reg_PCR[CURR_LEVEL] = (uint16_t)((pcr & ~(0x3u << 7)) | (apt << 7));
}

// Check if address is in shadow memory
// Flag set by Device_DMARead/Write to bypass shadow memory for DMA bus transfers

bool mms_is_address_shadow_memory(uint32_t addr, bool privileged)
{
    // DMA transfers go directly to physical RAM - never shadow memory
    if (g_dma_access)
    {
        return false;
    }

    // Shadow memory (page tables) only exists in the first 64K word address space.
    if (addr > 0xFFFF)
    {
        return false;
    }

    uint16_t pcr = g_reg->reg_PCR[CURR_LEVEL];
    unsigned char ring = pcr & 0x03;
    bool mms2_enabled =
        ((pcr & 1 << 2) != 0); // Is MMS-2 with 16-page-tables enabled on this PCR level ?


    if ((ring == 3) || (!STS_PAGING_ON_IS_SET) || privileged)
    {

        if (STS_EXTENDED_ADDRESSING_IS_SET)
        {
            if ((g_mms_type == MMS2) && mms2_enabled)
            {
                if ((addr >= 0xF800) && (addr <= 0xFFFF))
                {
                    return true;
                }
            }
            else
            {
                if ((addr >= 0xFE00) && (addr <= 0xFFFF))
                {
                    return true;
                }
            }
        }
        else
        {
            if ((addr >= 0xFF00) && (addr <= 0xFFFF))
            {
                return true;
            }
        }
    }

    return false;
}

// Read from virtual memory
int mms_read_virtual_memory(uint32_t virtual_address, bool use_apt)
{
    if (g_disasm)
    {
        disasm_set_isdata(virtual_address);
    }

    int pa = mms_map_virtual_to_physical(virtual_address, READ, use_apt);
    if (pa == -1)
    {
        return 0;
    }
    return mms_read_physical_memory(pa, false);
}

// Read indirect from virtual memory (used only for effective address calculation)
int mms_read_indirect_virtual_memory(uint32_t virtual_address, bool use_apt)
{
    int pa = mms_map_virtual_to_physical(virtual_address, READ_FETCH, use_apt);
    if (pa == -1)
    {
        return 0;
    }
    return mms_read_physical_memory(pa, false);
}

/* An instruction fetch: translate, then read; the physical address read goes to *out_pa (-1
 * when the translation refused, and then the word is 0). The one body of
 * mms_fetch_virtual_memory and mms_fetch_virtual_memory_at; inline so the plain fetch costs
 * nothing for the out parameter. */
static inline int fetch_virtual(uint32_t virtual_address, bool use_apt, int *out_pa)
{
    const int pa = mms_map_virtual_to_physical(virtual_address, FETCH, use_apt);
    *out_pa = pa;
    if (pa == -1)
    {
        return 0;
    }
    return mms_read_physical_memory(pa, false);
}

// Fetch from virtual memory
int mms_fetch_virtual_memory(uint32_t virtual_address, bool use_apt)
{
    int pa = -1;
    return fetch_virtual(virtual_address, use_apt, &pa);
}

/* The same fetch as mms_fetch_virtual_memory, and the physical address it read; *out_pa = -1
 * when the translation refused. For the code record (cpu_recorder.c). */
int mms_fetch_virtual_memory_at(uint32_t virtual_address, bool use_apt, int *out_pa)
{
    return fetch_virtual(virtual_address, use_apt, out_pa);
}

/* The page table the PCR names, by the rule of mms_map_virtual_to_physical (pcr_page_table);
 * -1 when paging is off. Only reads; for the recorder. */
int mms_page_table_of_pcr(uint16_t pcr, bool use_apt)
{
    if (!STS_PAGING_ON_IS_SET)
    {
        return -1;
    }
    PageTableMode ptm = Four;
    return (int)pcr_page_table(pcr, use_apt, &ptm);
}

/* The page table an instruction fetch at virtual_address uses on the current level, by the
 * rule of mms_map_virtual_to_physical; -1 when none (ring 3 reading the page-table shadow
 * memory, or paging off). Only reads; for the recorder. */
int mms_page_table_for_fetch(uint32_t virtual_address)
{
    const uint16_t pcr = g_reg->reg_PCR[CURR_LEVEL];
    if (is_ring3_shadow(pcr, virtual_address & 0xFFFFu))
    {
        return -1;
    }
    return mms_page_table_of_pcr(pcr, false);
}

// Write to virtual memory
void mms_write_virtual_memory(uint32_t virtual_address, uint16_t value, bool use_apt, WriteMode wm)
{
    if (g_disasm)
    {
        disasm_set_isdata(virtual_address);
    }

    int pa = mms_map_virtual_to_physical(virtual_address, WRITE, use_apt);
    /* TRACE: detect writes to VA 0x2F9D (_ov_saved_l_bss) - disabled */
    if (pa == -1)
    {
        return;
    }
    mms_write_physical_memory_wm(pa, value, false, wm);
}


// -- Registered physical memory banks -------------------------------------------
//
// The single source of truth for "what kind of memory is at this physical word".
// See the NdMemoryBank comment in cpu_types.h. Every address here is a WORD
// address; a byte address would classify the wrong half of memory.

void mms_memory_banks_init(void)
{
    ND100_CPU->memory_bank_count = 0;
    memset(ND100_CPU->memory_banks, 0, sizeof(ND100_CPU->memory_banks));

    // Installed local ND-100 RAM: g_nd_memsize words from word address 0. This is
    // the ECC/parity-checked memory (KMECCR) that SINTRAN's OPPSTART probe finds by
    // arming the ECCR simulate bits and reading a level-14 parity interrupt back.
    if (g_nd_memsize > 0)
    {
        (void)mms_memory_bank_register(0, g_nd_memsize, ND_MEM_LOCAL);
    }
}

bool mms_memory_bank_register(uint32_t start_word, uint32_t length_word, NDMemoryType type)
{
    return mms_memory_bank_register_backed(start_word, length_word, type, NULL, NULL, NULL);
}

bool mms_memory_bank_register_backed(uint32_t start_word, uint32_t length_word, NDMemoryType type,
                                     NdBankReadFn read, NdBankWriteFn write, void *ctx)
{
    if (length_word == 0)
    {
        return false;
    }
    if (ND100_CPU->memory_bank_count >= ND_MEMORY_BANK_MAX)
    {
        return false;
    }
    // Refuse a range that wraps the 32-bit word address space.
    if (start_word + length_word < start_word)
    {
        return false;
    }
    // Refuse any overlap with an already registered bank. Two banks claiming the
    // same word have no single correct type to report, so this is an error at
    // registration time rather than a silent priority rule at lookup time.
    for (int i = 0; i < ND100_CPU->memory_bank_count; i++)
    {
        uint32_t existing_start = ND100_CPU->memory_banks[i].start_word;
        uint32_t existing_end   = existing_start + ND100_CPU->memory_banks[i].length_word;
        if ((start_word < existing_end) && ((start_word + length_word) > existing_start))
        {
            return false;
        }
    }

    ND100_CPU->memory_banks[ND100_CPU->memory_bank_count].start_word  = start_word;
    ND100_CPU->memory_banks[ND100_CPU->memory_bank_count].length_word = length_word;
    ND100_CPU->memory_banks[ND100_CPU->memory_bank_count].type        = type;
    ND100_CPU->memory_banks[ND100_CPU->memory_bank_count].read        = read;
    ND100_CPU->memory_banks[ND100_CPU->memory_bank_count].write       = write;
    ND100_CPU->memory_banks[ND100_CPU->memory_bank_count].ctx         = ctx;
    ND100_CPU->memory_banks[ND100_CPU->memory_bank_count].exchange    = NULL;
    ND100_CPU->memory_bank_count++;
    return true;
}

/* The memory lock of a test-and-set - see cpu_types.h. ND-100 CPU thread only:
 * the held flag is that thread's own bookkeeping, not shared state. */
static void (*s_tset_lock_fn)(void) = NULL;
static void (*s_tset_unlock_fn)(void) = NULL;
/* The word the write half of the current test-and-set exchanged out of a shared
 * bank - see mms_tset_take_old(). ND-100 CPU thread only, like the flag above. */

bool mms_memory_bank_set_exchange(uint32_t start_word, NdBankExchangeFn exchange)
{
    for (int i = 0; i < ND100_CPU->memory_bank_count; i++)
    {
        if (ND100_CPU->memory_banks[i].start_word == start_word)
        {
            ND100_CPU->memory_banks[i].exchange = exchange;
            return true;
        }
    }
    return false;
}

bool mms_tset_take_old(uint16_t *old)
{
    if (!ND100_CPU->tset_old_valid)
    {
        return false;
    }
    ND100_CPU->tset_old_valid = false;
    if (old != NULL)
    {
        *old = ND100_CPU->tset_old;
    }
    return true;
}

void mms_set_tset_lock(void (*lock)(void), void (*unlock)(void))
{
    /* Both or neither: half a pair could take a lock it cannot give back. */
    if (lock == NULL || unlock == NULL)
    {
        s_tset_lock_fn = NULL;
        s_tset_unlock_fn = NULL;
        return;
    }
    s_tset_lock_fn = lock;
    s_tset_unlock_fn = unlock;
}

void mms_tset_lock_begin(void)
{
    ND100_CPU->tset_old_valid = false;
    if (s_tset_lock_fn != NULL && !ND100_CPU->tset_lock_held)
    {
        s_tset_lock_fn();
        ND100_CPU->tset_lock_held = true;
    }
}

void mms_tset_lock_end(void)
{
    if (ND100_CPU->tset_lock_held)
    {
        ND100_CPU->tset_lock_held = false;
        if (s_tset_unlock_fn != NULL)
        {
            s_tset_unlock_fn();
        }
    }
}

bool mms_memory_bank_unregister(uint32_t start_word)
{
    for (int i = 0; i < ND100_CPU->memory_bank_count; i++)
    {
        if (ND100_CPU->memory_banks[i].start_word != start_word)
        {
            continue;
        }
        for (int j = i; j < ND100_CPU->memory_bank_count - 1; j++)
        {
            ND100_CPU->memory_banks[j] = ND100_CPU->memory_banks[j + 1];
        }
        ND100_CPU->memory_bank_count--;
        memset(&ND100_CPU->memory_banks[ND100_CPU->memory_bank_count], 0, sizeof(ND100_CPU->memory_banks[0]));
        return true;
    }
    return false;
}

bool mms_memory_bank_register_over_local(uint32_t start_word, uint32_t length_word, NDMemoryType type,
                                         NdBankReadFn read, NdBankWriteFn write, void *ctx)
{
    uint32_t end_word = start_word + length_word;
    int hit = -1;

    if ((length_word == 0) || (end_word < start_word))
    {
        return false;
    }
    for (int i = 0; i < ND100_CPU->memory_bank_count; i++)
    {
        uint32_t bs = ND100_CPU->memory_banks[i].start_word;
        uint32_t be = bs + ND100_CPU->memory_banks[i].length_word;
        if ((start_word < be) && (end_word > bs))
        {
            if ((hit >= 0) || (ND100_CPU->memory_banks[i].type != ND_MEM_LOCAL) || (ND100_CPU->memory_banks[i].read != NULL) ||
                (ND100_CPU->memory_banks[i].write != NULL) || (start_word < bs) || (end_word > be))
            {
                return false; /* overlaps more than one bank, or something other than plain local RAM */
            }
            hit = i;
        }
    }
    if (hit < 0)
    {
        return mms_memory_bank_register_backed(start_word, length_word, type, read, write, ctx);
    }
    {
        uint32_t ls = ND100_CPU->memory_banks[hit].start_word;
        uint32_t le = ls + ND100_CPU->memory_banks[hit].length_word;
        int extra = 1 + ((end_word < le) ? 1 : 0) - ((start_word == ls) ? 1 : 0);

        if (ND100_CPU->memory_bank_count + extra > ND_MEMORY_BANK_MAX)
        {
            return false;
        }
        if (start_word > ls)
        {
            /* low part of local RAM keeps its slot (and its place in the lookup order) */
            ND100_CPU->memory_banks[hit].length_word = start_word - ls;
        }
        else
        {
            /* the range starts at the bank start: drop the local entry */
            for (int j = hit; j < ND100_CPU->memory_bank_count - 1; j++)
            {
                ND100_CPU->memory_banks[j] = ND100_CPU->memory_banks[j + 1];
            }
            ND100_CPU->memory_bank_count--;
            memset(&ND100_CPU->memory_banks[ND100_CPU->memory_bank_count], 0, sizeof(ND100_CPU->memory_banks[0]));
        }
        ND100_CPU->memory_banks[ND100_CPU->memory_bank_count].start_word = start_word;
        ND100_CPU->memory_banks[ND100_CPU->memory_bank_count].length_word = length_word;
        ND100_CPU->memory_banks[ND100_CPU->memory_bank_count].type = type;
        ND100_CPU->memory_banks[ND100_CPU->memory_bank_count].read = read;
        ND100_CPU->memory_banks[ND100_CPU->memory_bank_count].write = write;
        ND100_CPU->memory_banks[ND100_CPU->memory_bank_count].ctx = ctx;
        ND100_CPU->memory_bank_count++;
        if (end_word < le)
        {
            memset(&ND100_CPU->memory_banks[ND100_CPU->memory_bank_count], 0, sizeof(ND100_CPU->memory_banks[0]));
            ND100_CPU->memory_banks[ND100_CPU->memory_bank_count].start_word = end_word;
            ND100_CPU->memory_banks[ND100_CPU->memory_bank_count].length_word = le - end_word;
            ND100_CPU->memory_banks[ND100_CPU->memory_bank_count].type = ND_MEM_LOCAL;
            ND100_CPU->memory_bank_count++;
        }
    }
    return true;
}

bool mms_memory_bank_unregister_over_local(uint32_t start_word)
{
    uint32_t length_word = 0;

    for (int i = 0; i < ND100_CPU->memory_bank_count; i++)
    {
        if (ND100_CPU->memory_banks[i].start_word == start_word)
        {
            length_word = ND100_CPU->memory_banks[i].length_word;
            break;
        }
    }
    if (!mms_memory_bank_unregister(start_word))
    {
        return false;
    }
    if (start_word < g_nd_memsize)
    {
        uint32_t end_word = start_word + length_word;
        if (end_word > g_nd_memsize)
        {
            end_word = g_nd_memsize;
        }
        (void)mms_memory_bank_register(start_word, end_word - start_word, ND_MEM_LOCAL);
    }
    return true;
}

const NdMemoryBank *mms_memory_bank_lookup(uint32_t physical_word_address)
{
    for (int i = 0; i < ND100_CPU->memory_bank_count; i++)
    {
        uint32_t start = ND100_CPU->memory_banks[i].start_word;
        uint32_t end   = start + ND100_CPU->memory_banks[i].length_word;
        if ((physical_word_address >= start) && (physical_word_address < end))
        {
            return &ND100_CPU->memory_banks[i];
        }
    }
    return NULL;
}

// Classify a PHYSICAL WORD address into its ND-100 memory TYPE (local vs shared).
//
// A pure table lookup over the registered banks. Only LOCAL RAM (KMECCR) is
// ECC/parity checked, so this gates the parity path exactly like RetroCore's
// CheckECCR. An address no bank claims is ND_MEM_NONE.
//
// The argument is a WORD address. Passing a byte address here misclassifies
// everything above half the installed size - keep the word-address rule.
NDMemoryType mms_get_physical_memory_type(uint32_t physical_word_address)
{
    const NdMemoryBank *bank = mms_memory_bank_lookup(physical_word_address);
    if (bank == NULL)
    {
        return ND_MEM_NONE;
    }
    return bank->type;
}

// -- ECC Memory Parity: store-on-write latch + detect-on-read --------------------
// Mirrors RetroCore CpuND100.MMS.cs (CheckECCR / CheckWriteECCR / CheckReadECCR).
// Lives on the PHYSICAL read/write path so it ALSO covers EXAM/DEPO physical
// accesses - which is exactly how TPE CONFIGURATION / SINTRAN probe each bank:
// arm ECCR = SimBit0 + DisableECC(bit3), WRITE the bank (must latch the simulated
// bad ECC even with bit 3 set), then clear bit 3 and READ back; a level-14 parity
// interrupt => the bank has ECC => LOCAL, silence => MPM5. Only LOCAL ND-100 RAM
// (KMECCR) carries ECC. 0x13 = SimBit0(1<<0) | SimBit15(1<<1) | SimBit6(1<<4).
// Per-physical-word simulated bad-ECC latch (0 = good). MUST be per-address, not a
// single global (see nd_ecc_write_latch). Lazily allocated on first simulated error.
// Gating is per-word (a cheap array read), NOT a global count: a diagnostic that leaves
// some words latched (TPE MEM parity test) must not slow every later access - the WALK
// test does hundreds of millions of them.

static void nd_ecc_write_latch(int physical_address)
{
    // The three ECCR simulate bits packed as a byte: SimBit0(1<<0), SimBit15(1<<1), SimBit6(1<<4).
    uint8_t bits = 0;
    if ((gECCR & (1 << 0)) != 0)
    {
        bits |= (1 << 0);
    }
    if ((gECCR & (1 << 1)) != 0)
    {
        bits |= (1 << 1);
    }
    if ((gECCR & (1 << 4)) != 0)
    {
        bits |= (1 << 4);
    }

    if (physical_address < 0 || (uint32_t)physical_address >= g_nd_memsize)
    {
        return;
    }
    uint8_t latched = (ND100_CPU->ecc_latch != NULL) ? ND100_CPU->ecc_latch[physical_address] : 0;
    // Clean write to a clean word: nothing to store or clear (the common case, incl. WALK).
    if (bits == 0 && latched == 0)
    {
        return;
    }
    if (mms_get_physical_memory_type((uint32_t)physical_address) != ND_MEM_LOCAL)
    {
        return;
    }

    if (ND100_CPU->ecc_latch == NULL)
    {
        ND100_CPU->ecc_latch = (uint8_t *)calloc((size_t)g_nd_memsize, 1);
        if (ND100_CPU->ecc_latch == NULL)
        {
            return;
        }
    }

    // STORE-ON-WRITE, PER ADDRESS: a write recomputes THIS word's ECC - bad if a sim bit is
    // armed, good (cleared) otherwise - regardless of DisableECC(bit 3), which only gates
    // DETECTION on read. Per-address (not one global) so an unrelated read - e.g. an
    // instruction FETCH between MEM's write and its read-back - can't consume it.
    ND100_CPU->ecc_latch[physical_address] = bits;
}

static void nd_ecc_read_detect(int physical_address)
{
    uint8_t live = (uint8_t)(gECCR & 0x13); // live simulate bits
    if (physical_address < 0 || (uint32_t)physical_address >= g_nd_memsize)
    {
        return;
    }
    uint8_t latched = (ND100_CPU->ecc_latch != NULL) ? ND100_CPU->ecc_latch[physical_address] : 0;
    // Fast path: this word is clean AND no live simulate bit armed. (Per-word, so latched
    // errors elsewhere don't penalise reads of clean words - the WALK-test hang fix.)
    if (live == 0 && latched == 0)
    {
        return;
    }
    if ((gECCR & (1 << 3)) != 0)
    {
        return; // DisableECC gates DETECTION only
    }

    if (mms_get_physical_memory_type((uint32_t)physical_address) != ND_MEM_LOCAL)
    {
        return;
    }

    // Fire on EITHER a live simulate bit (deterministic capture-on-read, TPE PAGING test 11)
    // OR the per-address latch from a prior local write (MEM / SINTRAN CONFIG probe).
    uint16_t eff = (uint16_t)(live | latched);
    int ecc_bits = 0;
    if ((eff & (1 << 0)) != 0)
    {
        ecc_bits++;
    }
    if ((eff & (1 << 1)) != 0)
    {
        ecc_bits++;
    }
    if ((eff & (1 << 4)) != 0)
    {
        ecc_bits++;
    }
    if (ecc_bits == 0)
    {
        return;
    }

    uint16_t tmp_pea = physical_address & 0xFFFF;
    uint16_t tmp_pes = (physical_address >> 16) & 0xFF;
    uint16_t error_code = 0;
    if (ecc_bits == 1)
    {
        // Single-bit = CORRECTABLE. Real ECC hardware silently corrects it and raises the
        // level-14 parity interrupt ONLY when ECCR bit 2 (EnableParityInterruptOnAllErrors)
        // is set. Without this gate a residual single-bit latch - e.g. one left behind by
        // TPE MEM's PARITY-ERROR-DETECTION subtest - fires an UNHANDLED parity interrupt on
        // the next read during the WALK test, and the guest WAITs at PIL 14 (deadlock).
        // Mirrors RetroCore CheckReadECCR's EnableParityInterruptOnAllErrrors gate
        // (Emulated.HW/ND/CPU/ND100/CpuND100.MMS.cs).
        if ((gECCR & (1 << 2)) == 0)
        {
            if (latched != 0)
            {
                ND100_CPU->ecc_latch[physical_address] = 0; // consume/correct this word's latch
            }
            return; // corrected -> no interrupt
        }
        // Single bit, error table Figure 2.18, page 2-51 in ND-06.014.02
        if ((eff & (1 << 0)) != 0)
        {
            error_code = 3;
        }
        if ((eff & (1 << 1)) != 0)
        {
            error_code = 0x1C;
        }
        if ((eff & (1 << 4)) != 0)
        {
            error_code = 0x0D;
        }
        tmp_pes |= error_code << 8;
    }
    else
    {
        tmp_pes |= 1 << 13; // FATAL ERROR (multiple bits)
    }
    cpu_set_pea(tmp_pea);
    cpu_set_pes(tmp_pes);
    // Consume the per-address latch (the read corrects/clears that word's bad ECC).
    if (latched != 0)
    {
        ND100_CPU->ecc_latch[physical_address] = 0;
    }
    cpu_interrupt(14, 1 << 8); // PTY - MEMORY_PARITY_ERROR bit 8
}

/* Where a CPU read of a physical address lands. */
typedef enum
{
    PHYS_SHADOW,  // the page-table shadow memory (mms_read)
    PHYS_BANK,    // a memory bank with its own read (*bank_out set)
    PHYS_OUTSIDE, // outside memory
    PHYS_RAM,     // local RAM, g_volatile_memory
} PhysPlace;

/* The checks of the read path, without its actions (no watchpoint, no ECC, no out-of-range
 * handling): the one rule for mms_read_physical_memory and the write record's peek_physical.
 * The order matters: the shadow memory first, then a bank, which can sit ABOVE g_nd_memsize
 * because it is not local RAM (an MPM-5 window on the shared MFbus pool answers from ITS
 * store), then the bounds. */
static inline PhysPlace phys_place(int physical_address, bool privileged,
                                   const NdMemoryBank **bank_out)
{
    if (mms_is_address_shadow_memory(physical_address, privileged))
    {
        return PHYS_SHADOW;
    }
    if (physical_address < 0)
    {
        return PHYS_OUTSIDE;
    }
    const NdMemoryBank *bank = mms_memory_bank_lookup((uint32_t)physical_address);
    if (bank != NULL && bank->read != NULL)
    {
        *bank_out = bank;
        return PHYS_BANK;
    }
    if ((uint32_t)physical_address >= g_nd_memsize)
    {
        return PHYS_OUTSIDE;
    }
    return PHYS_RAM;
}

// Read from physical memory
int mms_read_physical_memory(int physical_address, bool privileged)
{
    if (physical_address < 0)
    {
        return 0x00;
    }

#ifdef WITH_DEBUGGER
    if (CPU_DEBUGGER_HERE && g_phys_watchpoint_count > 0 && phys_watchpoint_page_armed((uint32_t)physical_address) &&
        bkpt_phys_watchpoint_check((uint32_t)physical_address, false))
    {
        cpu_watchpoint_triggered((uint32_t)physical_address, false);
    }
#endif

    const NdMemoryBank *bank = NULL;
    switch (phys_place(physical_address, privileged, &bank))
    {
    case PHYS_SHADOW:
        return mms_read(physical_address);
    case PHYS_BANK:
        return bank->read(bank->ctx, (uint32_t)physical_address - bank->start_word);
    case PHYS_OUTSIDE:
        mms_handle_memory_out_of_range(physical_address);
        return 0x00;
    case PHYS_RAM:
        /* fall through */
    default:
        break;
    }

    nd_ecc_read_detect(physical_address);
    return g_volatile_memory.n_Array[physical_address];
}

// Wrapper for WritePhysicalMemoryWM to write a word (16 bits)
void mms_write_physical_memory(int physical_address, uint16_t value, bool privileged)
{
    mms_write_physical_memory_wm(physical_address, value, privileged, WRITEMODE_WORD);
}

/* A write from the memory bus, not from the CPU: a DMA transfer (device.c dev_dma_write) or a
 * program brought in from the disc (load_prog.c, as SINTRAN reads a :PROG into memory by disc
 * DMA). It reaches memory at every address; the page-table shadow memory at 177400B..177777B
 * answers only the CPU (mms_is_address_shadow_memory). */
void mms_dma_write_physical_memory(int physical_address, uint16_t value)
{
    g_dma_access = true;
    mms_write_physical_memory(physical_address, value, false);
    g_dma_access = false;
}

/* A read from the memory bus, not from the CPU: the memory word at every address, also at
 * 177400B..177777B, where the CPU sees the page-table shadow memory. For a copy of memory that
 * SINTRAN makes by DMA, such as a program's swap copy (MON 323B, nd100x_ndmon.c). */
int mms_dma_read_physical_memory(int physical_address)
{
    g_dma_access = true;
    const int result = mms_read_physical_memory(physical_address, false);
    g_dma_access = false;
    return result;
}

/* Is there memory for a DMA cycle at this address? The rule is phys_place's, as for the cycle
 * itself; nothing is read. A DMA controller learns this from its bus cycle: with no memory card
 * to answer, the cycle ends by timeout and not with BDRY (ND-06.016.01 sec V.5). */
bool mms_dma_memory_answers(int physical_address)
{
    const NdMemoryBank *bank = NULL;
    g_dma_access = true;
    const PhysPlace place = phys_place(physical_address, false, &bank);
    g_dma_access = false;
    return place != PHYS_OUTSIDE;
}

/* The word at a physical address as the write path sees it, read without the read path's
 * actions (no ECC check, no watchpoint); -1 for a memory bank that is not local RAM (its read
 * may act) or an address outside memory. For the write record. */
static int32_t peek_physical(int physical_address, bool privileged)
{
    const NdMemoryBank *bank = NULL;
    switch (phys_place(physical_address, privileged, &bank))
    {
    case PHYS_SHADOW:
        return mms_read(physical_address);
    case PHYS_RAM:
        return g_volatile_memory.n_Array[physical_address];
    case PHYS_BANK:
        /* fall through */
    case PHYS_OUTSIDE:
        /* fall through */
    default:
        return -1;
    }
}

/* A write into a range of the write record: the old word, the write itself (this function
 * again, with the record off for that one call, so the write path below is the only one), the new
 * word. Kept out of line so the write path pays one test when the record is off. */
static __attribute__((noinline)) void record_write(int physical_address, uint16_t value,
                                                   bool privileged, WriteMode wm)
{
    const int32_t old_value = peek_physical(physical_address, privileged);
    g_rec_writes_on = false;
    mms_write_physical_memory_wm(physical_address, value, privileged, wm);
    g_rec_writes_on = true;
    recorder_write_log(physical_address, old_value, peek_physical(physical_address, privileged),
                       g_dma_access);
}

// Write to physical memory (with writemode to handle MSB/LSB/WORD)
void mms_write_physical_memory_wm(int physical_address, uint16_t value, bool privileged,
                                  WriteMode wm)
{
    /* The write record (--record-writes, cpu_recorder.c): one test when it is off. */
    if (g_rec_writes_on && recorder_write_is_watched(physical_address))
    {
        record_write(physical_address, value, privileged, wm);
        return;
    }
#ifdef WITH_DEBUGGER
    if (CPU_DEBUGGER_HERE && g_phys_watchpoint_count > 0 && phys_watchpoint_page_armed((uint32_t)physical_address) &&
        bkpt_phys_watchpoint_check((uint32_t)physical_address, true))
    {
        cpu_watchpoint_triggered((uint32_t)physical_address, true);
    }
#endif

    if (mms_is_address_shadow_memory(physical_address, privileged))
    {
        switch (wm)
        {
        case WRITEMODE_MSB:
        {
            uint16_t cur = mms_read(physical_address);
            mms_write(physical_address, (cur & 0xFF) | (value << 8));
        }
        break;
        case WRITEMODE_LSB:
        {
            uint16_t cur = mms_read(physical_address);
            mms_write(physical_address, (cur & 0xFF00) | (value & 0xFF));
        }
        break;
        case WRITEMODE_WORD:
        default:
            mms_write(physical_address, value);
            break;
        }
        return;
    }

    // Check memory bounds
    /* As in the read path: a backed bank answers from its own store, above
     * installed local RAM if that is where it sits, and takes no ECC latch. */
    if (physical_address >= 0)
    {
        const NdMemoryBank *bank = mms_memory_bank_lookup((uint32_t)physical_address);
        if (bank != NULL && bank->write != NULL)
        {
            /* The write half of a test-and-set into a shared bank: one exchange,
             * so a release from the other CPU cannot land between the read and
             * this write. See mms_tset_take_old() in cpu_types.h. */
            if (ND100_CPU->tset_lock_held && bank->exchange != NULL && wm == WRITEMODE_WORD)
            {
                ND100_CPU->tset_old = bank->exchange(bank->ctx,
                                            (uint32_t)physical_address - bank->start_word, value);
                ND100_CPU->tset_old_valid = true;
                return;
            }
            bank->write(bank->ctx, (uint32_t)physical_address - bank->start_word, value, wm);
            return;
        }
    }

    if (((uint32_t)physical_address >= g_nd_memsize) || (physical_address < 0))
    {
        mms_handle_memory_out_of_range(physical_address);
        return;
    }

    nd_ecc_write_latch(physical_address);

    uint16_t *p_phy_addr;
    p_phy_addr = &g_volatile_memory.n_Array[physical_address];

    switch (wm)
    {
    case WRITEMODE_MSB: /* Even, which means MSB byte, or bits 15-8 */
        *p_phy_addr = (*p_phy_addr & 0xFF) | (value << 8);
        break;
    case WRITEMODE_LSB: /*Odd, which means LSB byte, or bits 7-0 */
        *p_phy_addr = (*p_phy_addr & 0xFF00) | (value & 0xFF);
        break;
    case WRITEMODE_WORD: // full word
    default:
        *p_phy_addr = value;
        break;
    }

    /*

    ushort *p_phy_addr;
    p_phy_addr = &VolatileMemory.n_Array[physicalAddress];
    *p_phy_addr = value;
 */
}

// Handle memory out of range error

void mms_handle_memory_out_of_range(uint32_t physical_address)
{
    cpu_set_pea(physical_address & 0xFFFF);
    cpu_set_pes((physical_address >> 16) & 0xFF);

    cpu_note_memory_fault(1u << 9u, physical_address);
    cpu_interrupt(14, 1 << 9); // Memory out of range
}

/// @brief Handle memory protection violation. Will TRAP the instruction
/// @param virtualAddress
void mms_handle_mpv(uint32_t virtual_address)
{
    if (ND100X_HOT_TRACE && Log_IsEnabled(LOG_CAT_MMS, LOG_TRACE))
    {
        static int mpv_count = 0;
        uint32_t vpn = (virtual_address >> 10) & 0x3F;
        if (mpv_count < 5)
        {
            /* Also dump the PTE that was used */
            uint16_t pcr = g_reg->reg_PCR[CURR_LEVEL];
            int use_apt = STS_PAGE_TABLE_MODE_IS_SET; /* data access uses APT when PTM=1 */
            uint32_t pt;
            if (use_apt)
            {
                pt = ((pcr & (1 << 2)) && (g_mms_type == MMS2)) ? (pcr >> 7) & 0xF
                                                                : (pcr >> 7) & 0x3;
            }
            else
            {
                pt = ((pcr & (1 << 2)) && (g_mms_type == MMS2)) ? (pcr >> 11) & 0xF
                                                                : (pcr >> 9) & 0x3;
            }
            uint32_t pte = mms_get_page_table_entry(pt, vpn, Sixteen);
            log_write(LOG_CAT_MMS, LOG_TRACE,
                      "HandleMPV: VA=%06o VPN=%d PT=%d PTe=0x%08X PIL=%d PC=%06o", virtual_address,
                      vpn, pt, pte, CURR_LEVEL, gPC);
        }
        mpv_count++;
    }
    cpu_note_memory_fault(1u << 2u, virtual_address);
    cpu_interrupt(14, 1 << 2);
}

/// @brief Handle page fault. Will TRAP the instruction
/// @param virtualAddress
void mms_handle_pf(uint32_t virtual_address)
{
    cpu_note_memory_fault(1u << 3u, virtual_address);
    cpu_interrupt(14, 1 << 3); // PF - PAGE_FAULT bit 3
}

// ---------------------------------------------------------------------------
// Debugger-only physical memory accessors.
//
// These bypass the MMU, watchpoint hooks, and protection traps so that the
// DAP debugger can inspect/modify any 22-bit physical address (e.g. kernel
// data above 64K in a split I/D 0411 binary) without disturbing CPU state.
//
// IMPORTANT: these are NOT called from the CPU hot path - only from
// debugger.c command handlers when WITH_DEBUGGER is enabled. The runtime
// memory access path (ReadPhysicalMemory / WritePhysicalMemoryWM) is
// unchanged, so when no watchpoints are active there is zero added cost
// per memory access.
// ---------------------------------------------------------------------------
int Dbg_ReadPhysicalMemory(uint32_t physical_address)
{
    const uint8_t *const here = ND100_CPU->pages_here;
    if (here != NULL && (physical_address >= (uint32_t)g_nd_memsize ||
                         (here[physical_address >> 13u] & (1u << ((physical_address >> 10u) & 7u))) == 0))
    {
        return -1;
    }
    /* A bank that is not local RAM (the MFbus pool a SINTRAN lane puts programs in) answers
     * from its own store and may sit above g_nd_memsize, as in mms_read_physical_memory. */
    const NdMemoryBank *bank = mms_memory_bank_lookup(physical_address);
    if (bank != NULL && bank->read != NULL)
    {
        return (int)bank->read(bank->ctx, physical_address - bank->start_word);
    }
    if (physical_address >= (uint32_t)g_nd_memsize)
    {
        return -1;
    }
    return (int)g_volatile_memory.n_Array[physical_address];
}

int Dbg_WritePhysicalMemory(uint32_t physical_address, uint16_t value)
{
    if (physical_address >= (uint32_t)g_nd_memsize)
    {
        return -1;
    }
    g_volatile_memory.n_Array[physical_address] = value;
    return 0;
}

// ---------------------------------------------------------------------------
// Debugger-only I-space / D-space virtual memory reads.
//
// These explicitly select the instruction (PT) or data (APT) page table
// from the current level's PCR, bypassing the STS_PAGE_TABLE_MODE_IS_SET + UseAPT logic in
// mapVirtualToPhysical.  No traps are generated and PGU/WIP bits are not
// modified, so these are safe to call from debugger command handlers
// without disturbing CPU state.
//
// This fixes the split I/D (PTM=1) debugger bug where disassembly of
// overlay code showed D-space garbage instead of I-space instructions.
// ---------------------------------------------------------------------------
static int dbg_map_virtual_to_physical(uint32_t virtual_address, bool use_apt, int8_t pil)
{
    virtual_address &= 0xFFFF;

    if (!g_paging_tables.isInitialized)
    {
        return -1;
    }

    int level = (pil >= 0 && pil <= 15) ? pil : CURR_LEVEL;
    uint16_t pcr = g_reg->reg_PCR[level];

    // Ring 3 shadow RAM access (the same helper as mms_map_virtual_to_physical)
    if (is_ring3_shadow(pcr, virtual_address))
    {
        return (int)virtual_address;
    }

    // No paging = identity map
    if (!STS_PAGING_ON_IS_SET)
    {
        return (int)(virtual_address & 0xFFFF);
    }

    uint32_t dip = virtual_address & 0x3FF;
    uint32_t vpn = (virtual_address >> 10) & 0x3F;
    uint32_t page_table;
    PageTableMode ptm;

    if (use_apt)
    {
        // D-space: APT field
        if ((pcr & (1 << 2)) != 0 && (g_mms_type == MMS2))
        {
            page_table = (pcr >> 7) & 0xF;
            ptm = Sixteen;
        }
        else
        {
            page_table = (pcr >> 7) & 0x03;
            ptm = Four;
        }
    }
    else
    {
        // I-space: PT field
        if ((pcr & (1 << 2)) != 0 && (g_mms_type == MMS2))
        {
            page_table = (pcr >> 11) & 0xF;
            ptm = Sixteen;
        }
        else
        {
            page_table = (pcr >> 9) & 0x03;
            ptm = Four;
        }
    }

    uint32_t page_table_entry = mms_get_page_table_entry(page_table, vpn, ptm);

    // Check if page is present (any permission bit set)
    if ((page_table_entry & (7L << 29)) == 0)
    {
        return -1;
    }

    uint16_t ppn;
    if (STS_EXTENDED_ADDRESSING_IS_SET)
    {
        ppn = (uint16_t)(page_table_entry & 0x3FFF);
    }
    else
    {
        ppn = (uint16_t)(page_table_entry & 0x1FF);
    }

    int physical_address = ((ppn << 10) | dip) & 0xFFFFFF;

    if ((uint32_t)physical_address >= g_nd_memsize &&
        mms_memory_bank_lookup((uint32_t)physical_address) == NULL)
    {
        return -1;
    }

    return physical_address;
}

// PIL-aware variants: pil=-1 means use CurrLEVEL (default)
int Dbg_ReadVirtualMemoryISpace_PIL(uint32_t virtual_address, int8_t pil)
{
    int pa = dbg_map_virtual_to_physical(virtual_address, false, pil);
    if (pa < 0)
    {
        return -1;
    }
    return Dbg_ReadPhysicalMemory((uint32_t)pa);
}

int Dbg_ReadVirtualMemoryDSpace_PIL(uint32_t virtual_address, int8_t pil)
{
    int pa = dbg_map_virtual_to_physical(virtual_address, true, pil);
    if (pa < 0)
    {
        return -1;
    }
    return Dbg_ReadPhysicalMemory((uint32_t)pa);
}

int Dbg_WriteVirtualMemoryISpace_PIL(uint32_t virtual_address, uint16_t value, int8_t pil)
{
    int pa = dbg_map_virtual_to_physical(virtual_address, false, pil);
    if (pa < 0)
    {
        return -1;
    }
    return Dbg_WritePhysicalMemory((uint32_t)pa, value);
}

int Dbg_WriteVirtualMemoryDSpace_PIL(uint32_t virtual_address, uint16_t value, int8_t pil)
{
    int pa = dbg_map_virtual_to_physical(virtual_address, true, pil);
    if (pa < 0)
    {
        return -1;
    }
    return Dbg_WritePhysicalMemory((uint32_t)pa, value);
}

// Backward-compatible wrappers (use current PIL)
int Dbg_ReadVirtualMemoryISpace(uint32_t virtual_address)
{
    return Dbg_ReadVirtualMemoryISpace_PIL(virtual_address, -1);
}

int Dbg_ReadVirtualMemoryDSpace(uint32_t virtual_address)
{
    return Dbg_ReadVirtualMemoryDSpace_PIL(virtual_address, -1);
}

int Dbg_WriteVirtualMemoryISpace(uint32_t virtual_address, uint16_t value)
{
    return Dbg_WriteVirtualMemoryISpace_PIL(virtual_address, value, -1);
}

int Dbg_WriteVirtualMemoryDSpace(uint32_t virtual_address, uint16_t value)
{
    return Dbg_WriteVirtualMemoryDSpace_PIL(virtual_address, value, -1);
}

// Check if privileged instruction execution is allowed
