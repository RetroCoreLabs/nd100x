/*
 * test_terminal_queue_threads.c - The console card's input queue filled on one host thread and
 * emptied on another.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * The telnet server's client thread (src/ndlib/telnetserver.c, client_thread_func -> inputFunc)
 * and the DAP thread (src/debugger/debugger.c) put keys into the queue with
 * terminal_queue_key_code while the CPU thread takes them off (terminal_tick,
 * terminal_take_queued_key). The count of keys was a plain volatile size_t, and count++ on
 * one thread and count-- on the other can lose one of the two: then a key stays in the
 * buffer that the count does not cover, or the count covers a slot never written.
 *
 * What is checked: one thread queues 2,000,000 bytes (a running pattern, waiting while the
 * queue is full), this thread takes them; every byte comes out once, in order, and the
 * queue is empty at the end. device_terminal.c is linked in directly, with the fakes of
 * test_terminal_trace.c.
 */

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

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

/* ---------------- the test ---------------------------------------------- */

#define BYTES 2000000L

static Device *g_dev;
static _Atomic int g_producer_done;

static void *producer(void *arg)
{
    (void)arg;
    for (long i = 0; i < BYTES; i++)
    {
        while (terminal_input_room(g_dev) == 0)
        {
            /* the queue is full: wait for the other thread, as the telnet thread does */
        }
        terminal_queue_key_code(g_dev, (uint8_t)(i % 251));
    }
    g_producer_done = 1;
    return NULL;
}

int main(void)
{
    printf("=== terminal input queue across two threads ===\n");
    g_dev = terminal_create_device(5);
    if (!g_dev)
    {
        printf("  FAIL: device created\n");
        return 1;
    }

    pthread_t t;
    if (pthread_create(&t, NULL, producer, NULL) != 0)
    {
        printf("  FAIL: thread started\n");
        return 1;
    }

    long got = 0;
    long wrong = 0;
    const time_t give_up = time(NULL) + 60;
    while (got < BYTES && time(NULL) < give_up)
    {
        int key = terminal_take_queued_key(g_dev);
        if (key < 0)
        {
            continue;
        }
        if (key != (int)(got % 251) && wrong++ == 0)
        {
            printf("  first wrong byte: number %ld is %d, should be %ld\n", got, key, got % 251);
        }
        got++;
    }
    /* The other thread ends once it has put in every byte; with a count that went wrong it
     * can wait for room forever, so it is given 10 s and not joined after that. */
    const time_t wait_end = time(NULL) + 10;
    while (!g_producer_done && time(NULL) < wait_end)
    {
    }
    const bool all_came = got == BYTES && g_producer_done;
    if (all_came)
    {
        pthread_join(t, NULL);
    }
    const size_t left = TERMINAL_QUEUE_SIZE - terminal_input_room(g_dev);

    int fail = 0;
    if (!all_came)
    {
        printf("  FAIL: %ld of %ld bytes came out in 60 s, the putting thread %s\n", got, BYTES, g_producer_done ? "ended" : "did not end");
        fail++;
    }
    if (wrong != 0)
    {
        printf("  FAIL: %ld bytes out of order, lost or doubled\n", wrong);
        fail++;
    }
    if (all_came && left != 0)
    {
        printf("  FAIL: the queue says %zu keys are left after all were taken\n", left);
        fail++;
    }
    printf("%s\n", fail ? "FAILURES PRESENT" : "every byte came out once, in order");
    if (!all_came)
    {
        fflush(stdout);
        _Exit(1); /* the putting thread may wait on a full queue that is not full */
    }
    free(g_dev->deviceData);
    free(g_dev);
    return fail ? 1 : 0;
}
