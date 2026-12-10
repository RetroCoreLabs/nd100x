/*
 * test_terminal_trace.c - Unit tests for the console input trace on the CPU side of the card.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * Fakes as in test_terminal_carrier.c: device_terminal.c is linked in directly, so the card's
 * real register handlers write the trace through their true entry points.
 *
 * What is checked (device_terminal.h, terminal_input_trace; BUGS.md D5): with
 * ND100X_INPUT_TRACE set, a CPU read of the input data register (IOX 300) writes an R line with
 * the byte read, and a CPU write of the input control register (IOX 303) writes an I line with
 * the whole 16-bit word. Before these two, a byte that reached the card but was never read by
 * SINTRAN could not be told apart in the trace.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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

/* The trace file read back whole (at most size - 1 bytes). */
static void read_file(const char *path, char *buf, size_t size)
{
    buf[0] = 0;
    FILE *f = fopen(path, "r");
    if (!f)
    {
        return;
    }
    size_t n = fread(buf, 1, size - 1, f);
    buf[n] = 0;
    fclose(f);
}

int main(void)
{
    printf("=== terminal input trace tests ===\n");

    char path[] = "/tmp/nd100x_trace_XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0, "trace file made");
    if (fd < 0)
    {
        return 1;
    }
    close(fd);
    setenv("ND100X_INPUT_TRACE", path, 1);

    Device *dev = terminal_create_device(5);
    CHECK(dev != NULL, "device created");
    if (!dev)
    {
        unlink(path);
        return 1;
    }
    dev->startAddress = 0300; /* the console card, IOX 300-307 */
    TerminalData *data = (TerminalData *)dev->deviceData;

    /* SINTRAN writes 44205B to the input control register in a boot (BUGS.md D5, measured). */
    dev->Write(dev, dev->startAddress + TERMINAL_WRITE_INPUT_CONTROL, 044205);

    /* A character on the card, then the CPU reads the data register. */
    data->uartInputBuf = 0101;
    data->inputStatus.bits.deviceReadyForTransfer = true;
    uint16_t got = dev->Read(dev, dev->startAddress + TERMINAL_READ_INPUT_DATA);
    CHECK(got == 0101, "the byte is read from IOX 300");

    char buf[256];
    read_file(path, buf, sizeof buf);
    const char *line_i = strstr(buf, "I 000300 044205\n");
    const char *line_r = strstr(buf, "R 000300 101\n");
    CHECK(line_i != NULL, "I line with the whole control word");
    CHECK(line_r != NULL, "R line with the byte read");
    CHECK(line_i != NULL && line_r != NULL && line_i < line_r,
          "lines in the order of the accesses");

    /* The fakes have no dev_destroy; free the two blocks terminal_create_device allocated. */
    free(dev->deviceData);
    free(dev);
    unlink(path);
    printf("%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
