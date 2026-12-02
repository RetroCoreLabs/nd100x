/*
 * test_panel_time.c - The front panel's clock: the host's date 30 years back.
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Copyright (c) 2026 Ronny Hansen
 *
 * The clock is a count of 12-hour periods since 1 January 1979 and the seconds in the period
 * (ND-06.015.02 p. 266). The date rule is nd-lang docs/analysis-sintran-dates.md section 6. panel.c
 * is linked in directly. Reading goes through TRR PANC as a program does it; the time zones move the
 * local time through the day, and the rule is checked with dates given to the function.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../src/cpu/cpu_types.h"
#include "../src/devices/panel/panel.h"

static struct CpuRegs s_regs;
struct CpuRegs *g_reg = &s_regs;

static int s_failures;

static void check(int ok, const char *what)
{
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok)
    {
        s_failures++;
    }
}

/* Days from 1 January 1979 to the date, counted year by year. */
static int days_since_1979(int year, int month, int day)
{
    static const int before[12] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
    int n = 0;
    for (int y = 1979; y < year; y++)
    {
        n += (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0)) ? 366 : 365;
    }
    if (month > 2 && year % 4 == 0 && (year % 100 != 0 || year % 400 == 0))
    {
        n++;
    }
    return n + before[month - 1] + day - 1;
}

static unsigned read_byte(unsigned pfunc)
{
    PancRegister c;
    PansRegister s;
    c.raw = 0;
    c.bits.pfunc = (uint16_t)(pfunc & 0xFu);
    c.bits.read_request = 1;
    gPANC = c.raw;
    panel_process_terminal_panc();
    s.raw = gPANS;
    return s.bits.rpan;
}

/* The clock read through the panel in time zone tz, against the host's local time 30 years back. */
static void read_in_zone(const char *tz)
{
    char what[80];
    setenv("TZ", tz, 1);
    tzset();
    panel_setup_pap();
    unsigned sec = 0;
    unsigned days = 0;
    time_t t0;
    time_t t1;
    do
    {
        t0 = time(NULL);
        sec = read_byte(STATUS_UPDATE_LOW_SECONDS) | (read_byte(STATUS_UPDATE_HIGH_SECONDS) << 8);
        days = read_byte(STATUS_UPDATE_LOW_DAYS) | (read_byte(STATUS_UPDATE_HIGH_DAYS) << 8);
        t1 = time(NULL);
    } while (t0 != t1);
    struct tm h = *localtime(&t0);
    int day = (h.tm_mon == 1 && h.tm_mday == 29) ? 28 : h.tm_mday;
    unsigned want_days = (unsigned)(days_since_1979(h.tm_year + 1870, h.tm_mon + 1, day) * 2 + (h.tm_hour >= 12 ? 1 : 0));
    unsigned want_sec = (unsigned)((h.tm_hour % 12) * 3600 + h.tm_min * 60 + h.tm_sec);
    (void)snprintf(what, sizeof what, "TZ %s: %u half days (want %u), %u s (want %u)", tz, days, want_days, sec, want_sec);
    check(days == want_days && sec == want_sec, what);
}

#ifndef PANEL_TIME_READ_ONLY
static void rule(int year, int month, int day, int hour, int half_days, int seconds, const char *what)
{
    struct tm h;
    uint16_t d = 0;
    uint16_t s = 0;
    memset(&h, 0, sizeof h);
    h.tm_year = year - 1900;
    h.tm_mon = month - 1;
    h.tm_mday = day;
    h.tm_hour = hour;
    panel_machine_time(&h, &d, &s);
    check(d == half_days && s == seconds, what);
}
#endif

int main(void)
{
    /* local times 6 hours apart: each half of the day is met */
    read_in_zone("AAA0");
    read_in_zone("BBB6");
    read_in_zone("CCC12");
    read_in_zone("DDD-6");
#ifndef PANEL_TIME_READ_ONLY
    rule(2009, 1, 1, 0, 2192, 0, "2009 would be 1979: 1 January 1982");
    rule(2011, 12, 31, 23, 2192, 0, "31 December 2011: 1 January 1982, 00.00.00");
    rule(2012, 1, 1, 13, 2193, 3600, "1 January 2012 13.00: 1982, the second half day, 1 hour");
    rule(2028, 2, 28, 0, 2 * days_since_1979(1998, 2, 28), 0, "28 February 2028: 28 February 1998");
    rule(2028, 2, 29, 0, 2 * days_since_1979(1998, 2, 28), 0, "29 February 2028: 28 February 1998 again");
    rule(2028, 3, 1, 0, 2 * days_since_1979(1998, 3, 1), 0, "1 March 2028: 1 March 1998");
    rule(2031, 1, 1, 11, 2 * days_since_1979(2001, 1, 1), 39600, "1 January 2031 11.00: 2001, on past 2000");
    rule(2044, 1, 1, 12, 2 * days_since_1979(2014, 1, 1) + 1, 0, "1 January 2044 12.00: 2014");
#endif
    printf("%s: %d failure(s)\n", s_failures ? "FAILED" : "passed", s_failures);
    return s_failures ? 1 : 0;
}
