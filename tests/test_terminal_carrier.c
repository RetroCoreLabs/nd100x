/*
 * test_terminal_carrier.c - Unit tests for the terminal card's carrier-missing bit.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * Following the test_drum.c pattern: device_terminal.c is linked in DIRECTLY together with FAKE
 * Device_* infrastructure provided here, so the terminal's real register handlers are exercised
 * through their true entry points without the machine.
 *
 * What is checked (ND-06.016.01 B.2.2, the V24 terminal card):
 *  - when a telnet client goes away, status bit 11 "carrier missing" is set in the input AND
 *    the output status register (output: "Bit 11: As for input channel"); SINTRAN's write path
 *    (DWRITE) reads it from the output status;
 *  - a space is queued, so SINTRAN's input path (TIAPD) sees a character with the bit set;
 *  - a device clear (input control bit 4) does not make a dead line look alive: bit 11 is the
 *    line signal as it is now, not a latched flag.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "device_terminal.h"
#include "devices_protos.h"

/* ---------------- fake device infrastructure ---------------------------- */

void dev_init(Device *dev, uint8_t thumbwheel, DeviceClass device_class, size_t block_size)
{
    (void)thumbwheel;
    (void)block_size;
    memset(dev, 0, sizeof(Device));
    dev->deviceClass = device_class;
}

uint32_t dev_register_address(Device *dev, uint32_t address)
{
    return dev ? address - dev->startAddress : 0;
}

void dev_set_interrupt_status(Device *dev, bool active, uint16_t level)
{
    (void)dev;
    (void)active;
    (void)level;
}

void dev_request_tick(void)
{
}

void dev_tick_io_delay(Device *dev)
{
    (void)dev;
}

void dev_queue_io_delay(Device *dev, uint32_t ticks, IODelayedCallback cb, int param, uint8_t irqlevel)
{
    (void)dev;
    (void)ticks;
    (void)cb;
    (void)param;
    (void)irqlevel;
}

uint8_t dev_get_odd_parity(uint8_t value)
{
    (void)value;
    return 0;
}

void dev_set_character_input(Device *dev, CharacterDeviceInputFunc input_func)
{
    (void)dev;
    (void)input_func;
}

void dev_output_character(Device *dev, char c)
{
    (void)dev;
    (void)c;
}

double cpu_throttle_get_mhz(void);
double cpu_throttle_get_mhz(void)
{
    return 1.0;
}

/* Logging off: every category at the lowest level. */
LogLevel g_log_min_level[LOG_CAT_COUNT];

void log_write(LogCategory cat, LogLevel lvl, const char *fmt, ...)
{
    (void)cat;
    (void)lvl;
    (void)fmt;
}

/* ---------------- tiny assert harness ----------------------------------- */

static int g_pass, g_fail;
// clang-format off
#define CHECK(cond, msg) do {                                            \
        if (cond) { g_pass++; }                                          \
        else { g_fail++; printf("  FAIL: %s  (%s:%d)\n", msg, __FILE__, __LINE__); } \
    } while (0)
// clang-format on

#define BIT11 (1u << 11)

static uint16_t input_status(Device *dev)
{
    return dev->Read(dev, dev->startAddress + TERMINAL_READ_INPUT_STATUS);
}

static uint16_t output_status(Device *dev)
{
    return dev->Read(dev, dev->startAddress + TERMINAL_READ_OUTPUT_STATUS);
}

int main(void)
{
    printf("=== terminal carrier tests ===\n");
    Device *dev = terminal_create_device(5);
    CHECK(dev != NULL, "device created");
    if (!dev)
    {
        return 1;
    }
    TerminalData *data = (TerminalData *)dev->deviceData;

    CHECK((input_status(dev) & BIT11) == 0, "carrier present at start (input status)");
    CHECK((output_status(dev) & BIT11) == 0, "carrier present at start (output status)");

    /* The telnet client goes away. */
    terminal_set_carrier(dev, true);
    CHECK((input_status(dev) & BIT11) != 0, "carrier missing in the input status");
    CHECK((output_status(dev) & BIT11) != 0, "carrier missing in the output status");
    CHECK(data->inputQueue.count == 1, "a space is queued so SINTRAN reads the status");

    /* SINTRAN does a device clear (input control bit 4): the line is still dead. */
    dev->Write(dev, dev->startAddress + TERMINAL_WRITE_INPUT_CONTROL, 0x0010);
    CHECK((input_status(dev) & BIT11) != 0, "carrier still missing after device clear (input)");
    CHECK((output_status(dev) & BIT11) != 0, "carrier still missing after device clear (output)");

    /* A new client connects. */
    terminal_set_carrier(dev, false);
    CHECK((input_status(dev) & BIT11) == 0, "carrier back (input status)");
    CHECK((output_status(dev) & BIT11) == 0, "carrier back (output status)");

    /* The fakes have no dev_destroy; free the two blocks terminal_create_device allocated
     * (LeakSanitizer in CI reports them once no pointer to them is left on the stack). */
    free(dev->deviceData);
    free(dev);
    printf("%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
