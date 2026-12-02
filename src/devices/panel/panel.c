/*
 * panel.c - Front panel emulation: message control, panel lamps, machine time.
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

#include "panel.h"

#include <stdlib.h>
#include <time.h>
#include <string.h>

#include "../devices_types.h"
#include "../devices_protos.h"
#include "../../cpu/cpu_types.h"
#include "../../cpu/cpu_protos.h"
static void update_machine_time(void);


static struct DisplayPanel *s_pap;


void panel_setup_pap(void)
{

    gPANS =
        0x8000; /* Tell system we are here (Bit 15 active will activate MOPC logic in MS20 in microcode every 20 ms)*/
    gPANS = gPANS | 0x4000; /* Set FULL which is active low, so not full */

    /* static storage: allocated once, never freed, cannot fail */
    static struct DisplayPanel s_pap_storage;
    memset(&s_pap_storage, 0, sizeof(s_pap_storage));
    s_pap = &s_pap_storage;

    update_machine_time();
}

static void process_message_control(PancRegister panc)
{
    MessageControl mc = (panc.bits.wpan & 0b111);


    switch (mc)
    {
    case STOP_ROTATING_MESSAGE:
        s_pap->function_mode = 0; // Stop rotating
        break;
    case RETURN_DISPLAY_TO_NORMAL:
        s_pap->function_mode = 1; // Return to normal
        break;
    case CLEAR_TEXT_BUFFER:
        s_pap->fdisp_cntr = 0;                                       // Clear display counter
        memset(s_pap->func_display, 0, sizeof(s_pap->func_display)); // Clear display buffer
        break;
    case ROTATE_MESSAGE:
        s_pap->function_mode = 2; // Start rotating
        break;
    case CLEAR_AND_ROTATE:
        s_pap->fdisp_cntr = 0;                                       // Clear display counter
        memset(s_pap->func_display, 0, sizeof(s_pap->func_display)); // Clear display buffer
        s_pap->function_mode = 2;                                    // Start rotating
        break;
    default:
        break;
    }
}

/// <summary>
/// Called from TRR logic when "TRR PANC" has been executed
/// Process the command in gPANC
/// </summary>
void panel_process_terminal_panc(void)
{
    if (!s_pap)
    {
        return;
    }

    PancRegister panc;
    panc.raw = gPANC;

    PansRegister pans;
    pans.raw = 0;

    // Update time from the Host realtime clock when reading
    if (panc.bits.read_request)
    {
        update_machine_time();
    }

    // Is this a system request?
    if (panc.bits.pfunc)
    {

        pans.bits.panel_present = 1; // yes, we are here
        pans.bits.input_pending = 1; // FIFO not full
        pans.bits.pan_interrupt = 1; // Yes, we have a PAN interrupt

        pans.bits.rpan = panc.bits.read_request; // Answering read or write request?
        pans.bits.pfunc = panc.bits.pfunc;       // whhat function are we responding to?

        switch (panc.bits.pfunc)
        {
        case STATUS_ILLEGAL:
            // TODO: Implement!
            break;
        case STATUS_FUTURE_EXTENSION:
            // TODO: Implement!
            break;
        case STATUS_MESSAGE_APPEND:
            if (panc.bits.read_request)
            {
                // Read request not implemented for message append
            }
            else
            {
                if (panc.bits.wpan != 0)
                {
                    if (panc.bits.wpan == 0x0E)
                    {
                        // "Shift Out" character - switch to alternate character set??
                        // Not implemented yet
                    }
                    else
                    {
                        char c = (char)panc.bits.wpan;

                        // Check if we have room in the buffer
                        if (s_pap->fdisp_cntr < sizeof(s_pap->func_display) - 1)
                        {
                            s_pap->func_display[s_pap->fdisp_cntr++] = c;
                        }
                    }
                }
            }
            break;
        case STATUS_MESSAGE_CONTROL:
            if (panc.bits.read_request)
            {
                // read what ?
            }
            else
            {
                process_message_control(panc);
            }
            break;
        case STATUS_UPDATE_LOW_SECONDS:
            if (panc.bits.read_request)
            {
                pans.bits.rpan = (uint16_t)(s_pap->seconds & 0xFF);
                pans.bits.read_panel_valid = 1; // Yes, we have a valid response
            }
            else
            {
                s_pap->seconds = (uint16_t)((s_pap->seconds & 0xff00) | panc.bits.wpan);
            }
            break;
        case STATUS_UPDATE_HIGH_SECONDS:
            if (panc.bits.read_request)
            {
                pans.bits.rpan = (uint16_t)(s_pap->seconds >> 8 & 0xFF);
                pans.bits.read_panel_valid = 1; // Yes, we have a valid response
            }
            else
            {
                s_pap->seconds = (s_pap->seconds & 0x00ff) | (panc.bits.wpan << 8);
            }
            break;
        case STATUS_UPDATE_LOW_DAYS:
            if (panc.bits.read_request)
            {
                pans.bits.rpan = (uint16_t)(s_pap->days & 0x00ff);
                pans.bits.read_panel_valid = 1; // Yes, we have a valid response
            }
            else
            {
                s_pap->days = (s_pap->days & 0xFF00) | panc.bits.wpan;
            }
            break;
        case STATUS_UPDATE_HIGH_DAYS:
            if (panc.bits.read_request)
            {
                pans.bits.rpan = (uint16_t)(s_pap->days >> 8 & 0x00ff);
                pans.bits.read_panel_valid = 1; // Yes, we have a valid response
            }
            else
            {
                s_pap->days = (s_pap->days & 0x00FF) | (uint16_t)(panc.bits.wpan << 8);
            }
            break;
        case STATUS_MEMORY_EXAMINE:
            // TODO: Implement!
            break;
        case STATUS_DATA_TO_EXAMINE:
            // TODO: Implement!
            break;
        case STATUS_ACTIVE_LEVELS:
            // TODO: Implement!
            break;
        case STATUS_OUT_EXAMINE_MODE:
            // TODO: Implement!
            break;
        case STATUS_SEND_LABEL:
            // TODO: Implement!
            break;
        case STATUS_F_TYPED:
            // TODO: Implement!
            break;
        default:
            break;
        }
    }
    gPANS = pans.raw;
}

// respond to TRR LMP
void panel_process_terminal_lamp(void)
{
    // read gLMP
    gPANS = 0x0000;
}
/* A year of the Gregorian calendar with a 29 February. */
static bool is_leap_year(int year)
{
    return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
}

/// <summary>
/// The panel clock for a host date
///
/// The clock is the number of 12-hour periods since 00:00:00 1.January 1979 (TBASE) and the
/// seconds in the period (ND-06.015.02 p. 266); 16 bits of periods last to 28 August 2068.
/// The date is the host's local date 30 years back, running on past 2000; 29 February is
/// 28 February; a date that would fall before 1982 is 1 January 1982, 00.00.00. The same rule as
/// ndmonlib's mon_date_host_to_sintran (nd-lang docs/analysis-sintran-dates.md section 6), which
/// a machine without ndmonlib cannot call.
/// </summary>
void panel_machine_time(const struct tm *host, uint16_t *half_days, uint16_t *seconds)
{
    static const int before_month[12] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
    int year = host->tm_year + 1900 - 30;
    int mon = host->tm_mon;
    int day = host->tm_mday;
    int sec = host->tm_hour * 3600 + host->tm_min * 60 + host->tm_sec;

    if (year < 1982)
    {
        year = 1982;
        mon = 0;
        day = 1;
        sec = 0;
    }
    else if (mon == 1 && day == 29 && !is_leap_year(year))
    {
        day = 28;
    }

    int days = before_month[mon] + day - 1;
    if (mon > 1 && is_leap_year(year))
    {
        days++;
    }
    for (int y = 1979; y < year; y++)
    {
        days += is_leap_year(y) ? 366 : 365;
    }

    *half_days = (uint16_t)(days * 2 + sec / 43200);
    *seconds = (uint16_t)(sec % 43200);
}

static void update_machine_time(void)
{
    time_t now = time(NULL);
    struct tm *tm_now = localtime(&now);

    if (tm_now != NULL)
    {
        panel_machine_time(tm_now, &s_pap->days, &s_pap->seconds);
    }
}
