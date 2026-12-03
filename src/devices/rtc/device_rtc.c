/*
 * device_rtc.c - Real-time clock device with ticks or wall-clock 50 Hz time base.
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


#include "device_rtc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32) || defined(_WIN64)
#include <windows.h>
#include "qpc_time.h"
#else
#include <time.h>
#endif

#include "../devices_types.h"
#include "../devices_protos.h"


// The CPU's speed setting (src/cpu/cpu.c: 0.5275 MHz, or -Z). In ticks mode 20 ms are that many
// instructions: 10550 at 0.5275 MHz. One source: the throttle (the original speed) and this clock
// agree whatever the setting.
extern double cpu_throttle_get_mhz(void);

static int rtc_period_ticks(void)
{
    const double ticks = cpu_throttle_get_mhz() * 20000.0;
    return ticks < 1.0 ? 1 : (int)(ticks + 0.5);
}

// RTC time base. Default (true, since 2026-10-08) is wall-clock: the pulse
// fires every 20 ms of host monotonic time, a real-time 50 Hz clock regardless
// of emulation speed. The alternative, [machine] rtc = ticks or --rtc=ticks,
// counts instruction ticks: one clock pulse per rtc_period_ticks() calls to rtc_tick,
// so the clock runs in emulated instruction time and its wall rate follows the
// effective instruction rate (deterministic; the unit tests select it
// explicitly). Default changed because an unthrottled host ran guest clocks
// about seven times too fast.
#define RTC_WALL_PERIOD_NS 20000000ULL /* 20 ms */

// The host clock is NOT read on every tick. rtc_tick runs once per ND-100
// instruction, and reading the clock there cost 9% of the ND-100 thread
// (measured with perf, 12-OCT-2026). It is read once per batch of ticks, and
// the batch is sized from the tick rate just measured so that a batch lasts
// about RTC_WALL_BATCH_NS: at full speed that is the cap of RTC_WALL_BATCH_MAX
// ticks, and when ticks come slowly (single-stepping, a debugger attached) the
// batch is 0 and every tick reads the clock, as before.
#define RTC_WALL_BATCH_NS 50000ULL /* 50 us, 1/400 of the period */
#define RTC_WALL_BATCH_MAX 64u
static bool rtc_wall_clock_mode = true;

void rtc_set_wall_clock_mode(bool enable)
{
    rtc_wall_clock_mode = enable;
}

static uint64_t rtc_now_ns(void)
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

static void rtc_reset(Device *self)
{
    RTCData *data = (RTCData *)self->deviceData;
    if (!data)
    {
        return;
    }

    // Clear all registers and status
    data->rtcCounter = 0;
    data->divisionNumberN = rtc_period_ticks();
    data->register1 = 0;

    data->statusRegister.raw = 0;
    data->controlRegister.raw = 0;
    data->nextPulseNs = 0;
    data->wallLastReadNs = 0;
    data->wallBatch = 0;
    data->wallSkip = 0;
}

static void rtc_clear_clock_ticks(Device *self)
{
    RTCData *data = (RTCData *)self->deviceData;
    if (!data)
    {
        return;
    }

    data->divisionNumberN = rtc_period_ticks(); /* -Z given after the start counts from here */
    data->rtcCounter = data->divisionNumberN;
    /* Wall-clock mode: deliberately do NOT touch nextPulseNs here. This is
     * called on IDENT and on the IOX clear-counter/restart writes the guest's
     * clock handler issues every tick; re-arming "now + 20 ms" from here makes
     * the period 20 ms PLUS the guest's service latency, which wrecks the rate
     * whenever emulation runs slower than real time (measured: 9.5 Hz instead
     * of 50 Hz on a debugger-loaded TSS boot). The wall-mode pulse train free-
     * runs in rtc_tick instead. This knowingly deviates from the documented
     * IOX 011 "next pulse exactly 20 ms later" phase reset - wall mode trades
     * that fidelity for a clock that keeps real time. */
}

static uint16_t rtc_tick(Device *self)
{
    if (!self)
    {
        return 0;
    }

    RTCData *data = (RTCData *)self->deviceData;
    if (!data)
    {
        return 0;
    }

    // Process I/O delays
    dev_tick_io_delay(self);

    // Count down the timer
    data->rtcCounter--;

    if (rtc_wall_clock_mode)
    {
        // Wall-clock mode: the counter keeps running for data-register readers,
        // but the pulse fires on host time, not on the countdown.
        if (data->rtcCounter <= 0)
        {
            data->rtcCounter = data->divisionNumberN;
        }

        if (data->wallSkip > 0)
        {
            data->wallSkip--;
            return self->interruptBits;
        }

        uint64_t now = rtc_now_ns();
        uint32_t batch = 0;
        if (data->wallLastReadNs != 0)
        {
            uint64_t per_tick = (now - data->wallLastReadNs) / ((uint64_t)data->wallBatch + 1u);
            if (per_tick == 0 || RTC_WALL_BATCH_NS / per_tick >= RTC_WALL_BATCH_MAX)
            {
                batch = RTC_WALL_BATCH_MAX;
            }
            else
            {
                batch = (uint32_t)(RTC_WALL_BATCH_NS / per_tick);
            }
        }
        data->wallLastReadNs = now;
        data->wallBatch = batch;
        data->wallSkip = batch;

        if (data->nextPulseNs == 0)
        {
            data->nextPulseNs = now + RTC_WALL_PERIOD_NS;
        }

        if (now >= data->nextPulseNs)
        {
            data->statusRegister.bits.readyForTransfer = true;
            if (data->statusRegister.bits.interruptEnabled)
            {
                dev_set_interrupt_status(self, true, self->interruptLevel);
            }
            rtc_clear_clock_ticks(self); // reload the countdown register only

            /* Free-running phase: advance by exactly one period so guest
             * service latency never stretches the train. If we have fallen
             * more than 10 periods (200 ms) behind - host stall, or a guest
             * too slow to service 50 Hz - drop the backlog and resync; a
             * short stall is caught up (back-to-back pulses as the guest
             * services them), a chronic one cannot queue unbounded. */
            data->nextPulseNs += RTC_WALL_PERIOD_NS;
            if ((int64_t)(now - data->nextPulseNs) > (int64_t)(10 * RTC_WALL_PERIOD_NS))
            {
                data->nextPulseNs = now + RTC_WALL_PERIOD_NS;
            }
        }
    }
    else if (data->rtcCounter <= 0)
    {
        data->statusRegister.bits.readyForTransfer = true;
        if (data->statusRegister.bits.interruptEnabled)
        {
            dev_set_interrupt_status(self, true, self->interruptLevel);
        }
        rtc_clear_clock_ticks(self);
    }

    return self->interruptBits;
}

static uint16_t rtc_read(Device *self, uint32_t address)
{
    if (!self)
    {
        return 0;
    }

    RTCData *data = (RTCData *)self->deviceData;
    uint16_t value = 0;
    uint32_t reg = dev_register_address(self, address);

    switch (reg)
    {
    case RTC_READ_DATA_REGISTER:
        value = (uint16_t)data->rtcCounter;
        break;

    case RTC_READ_STATUS:
        value = data->statusRegister.raw;
        break;

    default:
        break;
    }

    if (Log_IsEnabled(LOG_CAT_RTC, LOG_DEBUG))
    {
        log_write(LOG_CAT_RTC, LOG_DEBUG, "RTC Reading from address: %o value: %o\n", address,
                  value);
    }


    return value;
}

static void rtc_write(Device *self, uint32_t address, uint16_t value)
{
    if (!self)
    {
        return;
    }

    RTCData *data = (RTCData *)self->deviceData;
    uint32_t reg = dev_register_address(self, address);

    if (Log_IsEnabled(LOG_CAT_RTC, LOG_DEBUG))
    {
        log_write(LOG_CAT_RTC, LOG_DEBUG, "RTC Writing value: %o to address: %o\n", value, address);
    }

    switch (reg)
    {
    case RTC_CLEAR_COUNTER:
        rtc_clear_clock_ticks(self);
        data->statusRegister.bits.readyForTransfer = false;
        dev_set_interrupt_status(self, false, self->interruptLevel);
        break;

    case RTC_WRITE_CONTROL:
        data->controlRegister.raw = value;

        // Update status register
        data->statusRegister.bits.interruptEnabled = data->controlRegister.bits.interruptEnabled;

        // Handle interrupt enable/disable
        if (!data->statusRegister.bits.interruptEnabled)
        {
            dev_set_interrupt_status(self, false, self->interruptLevel);
        }


        // Clear ready for transfer if requested and clear interrupt bit 13 (Needed for testprogram TPE Monitor version B)
        if (data->controlRegister.bits.clearReadyForTransfer)
        {
            data->statusRegister.bits.readyForTransfer = 0;
            self->interruptBits &= ~(1 << 13);
            dev_irq_changed();
        }

        // Clear external hold signal if requested
        if (data->controlRegister.bits.clearExternalHold)
        {
            data->statusRegister.bits.externalHoldPulse = 0;
        }

        // Restart clock if requested
        if (data->controlRegister.bits.restartClock)
        {
            rtc_clear_clock_ticks(self); // reset countdown (and re-arm wall-clock pulse)
            data->clockCountingStarted = true;
        }
        break;

    default:
        break;
    }
}

static uint16_t rtc_ident(Device *self, uint16_t level)
{
    if (!self)
    {
        return 0;
    }

    RTCData *data = (RTCData *)self->deviceData;
    if (!data)
    {
        return 0;
    }

    if ((self->interruptBits & (1 << level)) != 0)
    {
        rtc_clear_clock_ticks(self);
        data->statusRegister.bits.interruptEnabled = false;

        if (Log_IsEnabled(LOG_CAT_RTC, LOG_DEBUG))
        {
            log_write(LOG_CAT_RTC, LOG_DEBUG, "RTC_Ident: %d\n", self->identCode);
        }
        dev_set_interrupt_status(self, false, level);
        return self->identCode;
    }
    /* The branch above returns, so reaching here means the level was not set. */
    LOG(LOG_CAT_RTC, LOG_DEBUG, "RTC_Ident: interrupt not set");
    return 0;
}

Device *rtc_create_device(uint8_t thumbwheel)
{
    Device *dev = malloc(sizeof(Device));
    if (!dev)
    {
        return NULL;
    }

    RTCData *data = malloc(sizeof(RTCData));
    if (!data)
    {
        free(dev);
        return NULL;
    }

    // Initialize device base structure
    dev_init(dev, thumbwheel, DEVICE_CLASS_RTC, 0);

    // Set up device-specific data
    memset(data, 0, sizeof(RTCData));

    // Set up device properties based on thumbwheel
    switch (thumbwheel)
    {
    case 0:
        dev->identCode = 01;
        dev->startAddress = 010;
        dev->endAddress = 013;
        dev->interruptLevel = 13;
        snprintf(dev->memoryName, sizeof(dev->memoryName), "%s", "RTC 1");
        break;
    case 1:
        dev->identCode = 02;
        dev->startAddress = 014;
        dev->endAddress = 017;
        dev->interruptLevel = 13;
        snprintf(dev->memoryName, sizeof(dev->memoryName), "%s", "RTC 2");
        break;
    case 2:
        dev->identCode = 06;
        dev->startAddress = 020;
        dev->endAddress = 023;
        dev->interruptLevel = 13;
        snprintf(dev->memoryName, sizeof(dev->memoryName), "%s", "RTC 3");
        break;
    default:
        LOG(LOG_CAT_RTC, LOG_WARN, "Unexpected thumbwheel code %d\n", thumbwheel);
        free(data);
        free(dev);
        return NULL;
    }

    // Set up device function pointers
    dev->Reset = rtc_reset;
    dev->Tick = rtc_tick;
    dev->tickAlways = true;
    dev->Read = rtc_read;
    dev->Write = rtc_write;
    dev->Ident = rtc_ident;
    dev->deviceData = data;

    LOG(LOG_CAT_RTC, LOG_INFO, "RTC device created: %s\n", dev->memoryName);
    return dev;
}
