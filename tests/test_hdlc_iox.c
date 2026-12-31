/*
 * test_hdlc_iox.c - The HDLC card seen from the CPU: every IOX register, status bit and DMA command.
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
 * What this pins: the behaviour of device_hdlc.c (with the COM5025 chip model,
 * the DMA engine and the modem layer behind it) as SINTRAN sees it - the value
 * every IOX returns, what every IOX write changes, which interrupt level is
 * raised, what the DMA commands write into memory and which bytes leave for the
 * socket. It was written and made to pass on the code as it is BEFORE the
 * COM5025 chip model is replaced (src/devices/hdlc/doc/com5025-removal.md); the
 * same file must pass unchanged afterwards.
 *
 * It looks at the card only through its edges: Read/Write/Tick/Ident of the
 * Device, the physical memory the card reads and writes by DMA (a fake memory
 * here), the modem receive callback and hdlc_bridge_inject_rx for incoming
 * bytes, and the modem transmit queue for outgoing bytes. It never reads the
 * chip model's state, so it survives the chip's removal.
 *
 * Two kinds of test:
 *   - per register / per signal tests (test_iox_*, test_dma_*, test_rx_*, test_tx_*);
 *   - sequence tests (test_seq_*) that replay, IOX for IOX, a recorded
 *     SINTRAN K boot (two nd100x machines over HDLC TCP, XMSG START-LINK, link
 *     in Run): start-up, receiver set-up, send, receive. Each sequence is one
 *     step table; each step cites the log line it comes from.
 *
 * Register offsets are octal (IOX+10 is register 8). ND values are octal in
 * the comments and in the code, as on the machine.
 *
 * Run with --two-cards to run the two-card test: each card has its own chip
 * signal block (hdlc_signals.h), so one card never sees another's registers.
 * It failed while the COM5025 model kept one static register block for every
 * card; ctest runs it as hdlc_iox_two_cards.
 *
 * After the chip removal the checks that pinned programmed-I/O behaviour
 * (iox5_tbmt, maintenance_loopback) assert the new defined behaviour: TBMT
 * stays 0 after an IOX+5 write and IOX+0 reads 0.
 *
 * Output ends with "TB_RESULT: PASS" or "TB_RESULT: FAIL"; the exit code is 0
 * only on PASS.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cpu_types.h"
#include "devices_types.h"
#include "devices_protos.h"
#include "hdlc/device_hdlc.h"
#include "hdlc/modem.h"

/* ------------------------------------------------------------------------ */
/* Stubs for the CPU side: physical memory for the card's DMA.               */
/* ------------------------------------------------------------------------ */

Nd100Cpu g_nd100_cpu;

#define MEM_WORDS (1u << 20) /* 20-bit physical address: bank (4 bits) + 16 */
static uint16_t s_mem[MEM_WORDS];

int mms_read_physical_memory(int physical_address, bool privileged);
void mms_write_physical_memory(int physical_address, uint16_t value, bool privileged);
void mms_dma_write_physical_memory(int physical_address, uint16_t value);

int mms_read_physical_memory(int physical_address, bool privileged)
{
    (void)privileged;
    if (physical_address < 0 || (uint32_t)physical_address >= MEM_WORDS)
    {
        return 0;
    }
    return s_mem[physical_address];
}

void mms_write_physical_memory(int physical_address, uint16_t value, bool privileged)
{
    (void)privileged;
    if (physical_address >= 0 && (uint32_t)physical_address < MEM_WORDS)
    {
        s_mem[physical_address] = value;
    }
}

void mms_dma_write_physical_memory(int physical_address, uint16_t value)
{
    mms_write_physical_memory(physical_address, value, false);
}

/* ------------------------------------------------------------------------ */
/* Checks                                                                    */
/* ------------------------------------------------------------------------ */

static int s_checks = 0;
static int s_failed = 0;
static const char *s_test = "";

/* Every check compares an exact value; both sides are printed in octal. */
static void check_eq(uint32_t actual, uint32_t expected, const char *what, int line)
{
    s_checks++;
    if (actual != expected)
    {
        s_failed++;
        printf("  FAIL %s: %s: got %06o expected %06o (line %d)\n", s_test, what,
               (unsigned)actual, (unsigned)expected, line);
    }
}

#define CHECK_EQ(actual, expected, what) check_eq((uint32_t)(actual), (uint32_t)(expected), (what), __LINE__)

/* ------------------------------------------------------------------------ */
/* Register offsets (octal), as SINTRAN names them                           */
/* ------------------------------------------------------------------------ */

#define RRDR 000 /* read receiver data           */
#define WPCR 001 /* write parameter control      */
#define RRSR 002 /* read receiver status         */
#define WSAR 003 /* write sync/address           */
#define WCHL 004 /* "character length" (read!)   */
#define WTDR 005 /* write transmitter data       */
#define RTSR 006 /* read transmitter status      */
#define WTCR 007 /* write transmitter control    */
#define RRTS 010 /* read receiver transfer status  */
#define WRTC 011 /* write receiver transfer control */
#define RTTS 012 /* read transmitter transfer status */
#define WTTC 013 /* write transmitter transfer control */
#define RDMA 014 /* read DMA address             */
#define WDMA 015 /* write DMA address            */
#define RDCR 016 /* read DMA command             */
#define WDCR 017 /* write DMA command            */

/* Receiver transfer status / control bits (device_hdlc.h). */
#define RS_DATA_AVAIL   0000001
#define RS_STATUS_AVAIL 0000002
#define RS_RX_ACTIVE    0000004
#define RS_SYNC_FLAG    0000010
#define RS_DMA_REQ      0000020 /* never seen by a read: see note at test_rx_frame */
#define RS_SD           0000040
#define RS_DSR          0000100
#define RS_BLOCK_END    0000400
#define RS_FRAME_END    0001000
#define RS_LIST_END     0002000
#define RS_LIST_EMPTY   0004000
#define RS_OVERRUN      0100000

#define RC_DATA_AVAIL_IE   0000001
#define RC_STATUS_AVAIL_IE 0000002
#define RC_RXE             0000004
#define RC_RXDMA           0000010
#define RC_DMA_IE          0000020
#define RC_DEVCLEAR_MAINT  0000040
#define RC_DTR             0000100
#define RC_MODEM_IE        0000200
#define RC_BLOCK_END_IE    0000400
#define RC_FRAME_END_IE    0001000
#define RC_LIST_END_IE     0002000

/* Transmitter transfer status / control bits. */
#define TS_TBMT        0000001
#define TS_UNDERRUN    0000002
#define TS_TX_ACTIVE   0000004
#define TS_DMA_REQ     0000020
#define TS_RFS         0000100
#define TS_BLOCK_END   0000400
#define TS_FRAME_END   0001000
#define TS_LIST_END    0002000
#define TS_TX_FINISHED 0004000

#define TC_TBMT_IE      0000001
#define TC_UNDERRUN_IE  0000002
#define TC_TXE          0000004
#define TC_TXDMA        0000010
#define TC_DMA_IE       0000020
#define TC_HALF_DUPLEX  0000040
#define TC_RTS          0000100
#define TC_MODEM_IE     0000200
#define TC_FRAME_END_IE 0001000

/* DMA commands: command in bits 8-10, bank in bits 0-3 of the IOX+17 word. */
#define CMD_DEVICE_CLEAR 0000000
#define CMD_INITIALIZE   0000400
#define CMD_RX_START     0001000
#define CMD_RX_CONTINUE  0001400
#define CMD_TX_START     0002000
#define CMD_DUMP_DATA    0002400
#define CMD_DUMP_REGS    0003000
#define CMD_LOAD_REGS    0003400

/* List keys (dma_enum.h): key in bits 8-10, RCOST/flags in bits 0-7. */
#define KEY_EMPTY_RX   0001000
#define KEY_FULL_RX    0001400
#define KEY_TO_SEND    0002000
#define KEY_SENT       0002400
#define KEY_NEW_LIST   0003000
#define KEY_RSOM       0000001
#define KEY_REOM       0000002

/* Fake memory layout (word addresses inside one bank). */
#define PARAM_BLOCK 0001000
#define RX_LIST     0002000
#define RX_BUF0     0003000
#define RX_BUF1     0003400
#define TX_LIST     0004000
#define TX_BUF      0005000
#define DUMP_AREA   0006000

#define BANK(b) ((uint32_t)(b) << 16)

#define IDENT_CARD1 0150 /* thumbwheel 1 */
#define IDENT_CARD2 0151 /* thumbwheel 2 */

/* ------------------------------------------------------------------------ */
/* The card                                                                  */
/* ------------------------------------------------------------------------ */

static Device *s_dev;

/* Make a card the way devicemanager.c does: create, then reset. */
static Device *card_new(uint8_t thumbwheel)
{
    Device *dev = hdlc_create_device(thumbwheel);
    if (dev)
    {
        dev_reset(dev);
    }
    return dev;
}

static void card_free(Device *dev)
{
    if (dev)
    {
        dev_destroy(dev);
        free(dev);
    }
}

static void begin(const char *name)
{
    s_test = name;
    memset(s_mem, 0, sizeof s_mem);
    s_dev = card_new(1);
    if (!s_dev)
    {
        printf("  FAIL %s: hdlc_create_device(1) returned NULL\n", name);
        s_failed++;
        exit(1);
    }
}

static void end(void)
{
    card_free(s_dev);
    s_dev = NULL;
}

static uint16_t rd_on(Device *dev, uint32_t reg)
{
    return dev->Read(dev, dev->startAddress + reg);
}

static void wr_on(Device *dev, uint32_t reg, uint16_t value)
{
    dev->Write(dev, dev->startAddress + reg, value);
}

static uint16_t rd(uint32_t reg)
{
    return rd_on(s_dev, reg);
}

static void wr(uint32_t reg, uint16_t value)
{
    wr_on(s_dev, reg, value);
}

static void ticks(int n)
{
    for (int i = 0; i < n; i++)
    {
        (void)s_dev->Tick(s_dev);
    }
}

static uint32_t level(int lvl)
{
    return (s_dev->interruptBits >> (uint32_t)lvl) & 1u;
}

/* IDENT on a level: returns the ident code (0 when the card does not interrupt
 * on that level) and lets the card drop the request, as the CPU does. */
static uint16_t ident(int lvl)
{
    return s_dev->Ident(s_dev, (uint16_t)lvl);
}

static ModemState *modem_of(Device *dev)
{
    return ((HDLCData *)dev->deviceData)->modem;
}

/* The socket side: a connected link with carrier, done the way the native
 * modem does it without starting its worker thread: modem_start raises DSR
 * and signal detect through the callbacks (modem.c:754-766), the worker sets
 * "connected" when the TCP peer is there (modem.c:383). Nothing is opened. */
static void connect_line(void)
{
    ModemState *m = modem_of(s_dev);
    m->dataSetReady = true;
    m->signalDetector = true;
    m->onDataSetReady(m->hdlcDevice, true);
    m->onSignalDetector(m->hdlcDevice, true);
    atomic_store(&m->connected, true);
}

/* Bytes the card has handed to the socket side so far (the modem transmit
 * queue), taken out of the queue. */
static int take_sent(uint8_t *out, int max)
{
    ModemState *m = modem_of(s_dev);
    int n = 0;
    while (n < max && m->txQueue.tail != m->txQueue.head)
    {
        int t = m->txQueue.tail;
        out[n++] = m->txQueue.buf[t];
        m->txQueue.tail = (t + 1) % MODEM_QUEUE_SIZE;
    }
    return n;
}

/* ------------------------------------------------------------------------ */
/* HDLC-over-TCP framing, written here from the standard (not from          */
/* hdlc_frame.c), so the card's framing is checked against an independent   */
/* copy: flag 0x7E, bytes 0x7E/0x7D escaped as 0x7D, byte^0x20, CCITT FCS     */
/* (reflected 0x8408, start 0xFFFF, complemented, low byte first), flag.      */
/* ------------------------------------------------------------------------ */

static uint16_t fcs16(const uint8_t *data, int len)
{
    uint16_t fcs = 0xFFFFu;
    for (int i = 0; i < len; i++)
    {
        fcs ^= data[i];
        for (int b = 0; b < 8; b++)
        {
            fcs = (fcs & 1u) ? (uint16_t)((fcs >> 1u) ^ 0x8408u) : (uint16_t)(fcs >> 1u);
        }
    }
    return (uint16_t)(fcs ^ 0xFFFFu);
}

static void put_stuffed(uint8_t *out, int *n, uint8_t byte)
{
    if (byte == 0x7Eu || byte == 0x7Du)
    {
        out[(*n)++] = 0x7Du;
        out[(*n)++] = (uint8_t)(byte ^ 0x20u);
    }
    else
    {
        out[(*n)++] = byte;
    }
}

static int build_frame(const uint8_t *data, int len, uint8_t *out)
{
    int n = 0;
    uint16_t fcs = fcs16(data, len);
    out[n++] = 0x7Eu;
    for (int i = 0; i < len; i++)
    {
        put_stuffed(out, &n, data[i]);
    }
    put_stuffed(out, &n, (uint8_t)(fcs & 0xFFu));
    put_stuffed(out, &n, (uint8_t)(fcs >> 8u));
    out[n++] = 0x7Eu;
    return n;
}

/* A payload with both bytes that need escaping. */
static const uint8_t PAYLOAD[] = {0x01u, 0x3Fu, 0x7Eu, 0x7Du, 0x55u};
#define PAYLOAD_LEN 5

/* ------------------------------------------------------------------------ */
/* Memory helpers                                                            */
/* ------------------------------------------------------------------------ */

/* The INITIALIZE parameter block (dma_engine.c, from the card manual):
 * PCR, sync/address, character length, displacement 1, displacement 2,
 * max receive block length, checksum. */
static void put_params(uint32_t at, uint16_t pcr, uint16_t sar, uint16_t chl, uint16_t d1,
                       uint16_t d2, uint16_t maxlen, uint16_t checksum)
{
    s_mem[at + 0] = pcr;
    s_mem[at + 1] = sar;
    s_mem[at + 2] = chl;
    s_mem[at + 3] = d1;
    s_mem[at + 4] = d2;
    s_mem[at + 5] = maxlen;
    s_mem[at + 6] = checksum;
}

/* One list entry: key, byte count, address bits 16-23, address bits 0-15. */
static void put_entry(uint32_t at, uint16_t key, uint16_t count, uint32_t data_addr)
{
    s_mem[at + 0] = key;
    s_mem[at + 1] = count;
    s_mem[at + 2] = (uint16_t)((data_addr >> 16) & 0xFFu);
    s_mem[at + 3] = (uint16_t)(data_addr & 0xFFFFu);
}

/* Byte i of a buffer, high byte of a word first. */
static uint8_t mem_byte(uint32_t buffer, int i)
{
    uint16_t w = s_mem[buffer + (uint32_t)(i / 2)];
    return (i % 2) == 0 ? (uint8_t)(w >> 8) : (uint8_t)(w & 0xFFu);
}

static void put_bytes(uint32_t buffer, const uint8_t *data, int len)
{
    for (int i = 0; i < len; i++)
    {
        uint32_t a = buffer + (uint32_t)(i / 2);
        if ((i % 2) == 0)
        {
            s_mem[a] = (uint16_t)((s_mem[a] & 0x00FFu) | ((uint16_t)data[i] << 8));
        }
        else
        {
            s_mem[a] = (uint16_t)((s_mem[a] & 0xFF00u) | data[i]);
        }
    }
}

/* DMA command: address at IOX+15, command + bank at IOX+17. */
static void dma_cmd(uint16_t addr, uint16_t cmd_and_bank)
{
    wr(WDMA, addr);
    wr(WDCR, cmd_and_bank);
}

/* INITIALIZE with displacements 0/0 and a 128-byte (0200) receive block. */
static void initialize_default(void)
{
    put_params(PARAM_BLOCK, 0, 0, 0, 0, 0, 0200, 0);
    dma_cmd(PARAM_BLOCK, CMD_INITIALIZE);
}

/* Receive list with two empty 128-byte buffers then end of list. */
static void put_rx_list2(uint32_t bank)
{
    put_entry(BANK(bank) + RX_LIST + 0, KEY_EMPTY_RX, 0, BANK(bank) + RX_BUF0);
    put_entry(BANK(bank) + RX_LIST + 4, KEY_EMPTY_RX, 0, BANK(bank) + RX_BUF1);
    s_mem[BANK(bank) + RX_LIST + 8] = 0;
}

/* Inject one well-formed frame of the payload through the modem receive callback. */
static void receive_frame_via_modem(void)
{
    uint8_t frame[32];
    int n = build_frame(PAYLOAD, PAYLOAD_LEN, frame);
    ModemState *m = modem_of(s_dev);
    m->onReceivedData(s_dev, frame, n);
}

static void receive_frame_via_bridge(void)
{
    uint8_t frame[32];
    int n = build_frame(PAYLOAD, PAYLOAD_LEN, frame);
    hdlc_bridge_inject_rx(s_dev, frame, n);
}

/* Enough device ticks for the receiver to take one frame from its byte queue
 * (it waits 500 ticks between frames, dma_receiver.c) and for the transmitter
 * to send (it waits 10 ticks after TRANSMITTER START, dma_transmitter.c). */
#define SETTLE 600

/* ======================================================================== */
/* Per-register tests                                                       */
/* ======================================================================== */

/* After create + reset (power on / master clear). */
static void test_reset_state(void)
{
    begin("reset_state");
    CHECK_EQ(s_dev->startAddress, 01640, "card 1 base address");
    CHECK_EQ(s_dev->endAddress, 01657, "card 1 last address");
    CHECK_EQ(rd(RRTS), 0, "IOX+10 receive transfer status after reset = 000000");
    CHECK_EQ(rd(RTTS), TS_TBMT, "IOX+12 transmit transfer status after reset = 000001 (TBMT)");
    CHECK_EQ(rd(RRDR), 0, "IOX+0 receiver data after reset");
    CHECK_EQ(rd(RRSR), 0, "IOX+2 receiver status after reset");
    CHECK_EQ(rd(RTSR), 0, "IOX+6 transmitter status after reset");
    CHECK_EQ(rd(RDMA), 0, "IOX+14 DMA address after reset");
    CHECK_EQ(rd(RDCR), 0, "IOX+16 DMA command after reset");
    CHECK_EQ(s_dev->interruptBits, 0, "no interrupt after reset");
    CHECK_EQ(ident(12), 0, "IDENT 12 with nothing pending answers 0");
    CHECK_EQ(ident(13), 0, "IDENT 13 with nothing pending answers 0");
    end();
}

/* Write-only offsets read 0; writes to read-only offsets change nothing. */
static void test_iox_unused_directions(void)
{
    begin("iox_unused_directions");
    static const uint32_t write_only[] = {WPCR, WSAR, WTDR, WTCR, WRTC, WTTC, WDMA, WDCR};
    for (size_t i = 0; i < sizeof write_only / sizeof write_only[0]; i++)
    {
        CHECK_EQ(rd(write_only[i]), 0, "read of a write-only offset returns 0");
    }
    CHECK_EQ(rd(RTTS), TS_TBMT, "reading write-only offsets left IOX+12 alone");

    /* Writes to the read offsets +0 +2 +6 +10 +12 +14 +16 do nothing. */
    wr(RRDR, 0177777);
    wr(RRSR, 0177777);
    wr(RTSR, 0177777);
    wr(RRTS, 0177777);
    wr(RTTS, 0177777);
    wr(RDMA, 0177777);
    wr(RDCR, 0177777);
    CHECK_EQ(rd(RRTS), 0, "IOX+10 unchanged by writes to read offsets");
    CHECK_EQ(rd(RTTS), TS_TBMT, "IOX+12 unchanged by writes to read offsets");
    CHECK_EQ(rd(RTSR), 0, "IOX+6 unchanged by writes to read offsets");
    CHECK_EQ(rd(RDMA), 0, "IOX+14 unchanged by a write to IOX+14");
    CHECK_EQ(rd(RDCR), 0, "IOX+16 unchanged by a write to IOX+16");
    CHECK_EQ(s_dev->interruptBits, 0, "no interrupt from writes to read offsets");
    end();
}

/* IOX+1 and IOX+3 are stored; only DUMP DATA MODULE reads them back. IOX+14
 * returns the address last written at IOX+15. */
static void test_iox_pcr_sar_dma_address(void)
{
    begin("iox_pcr_sar_dma_address");
    wr(WPCR, 0177625); /* only the low byte is kept: 0225 */
    wr(WSAR, 0177452); /* low byte 0052 */
    wr(WDMA, 0123456);
    CHECK_EQ(rd(RDMA), 0123456, "IOX+14 reads back the IOX+15 address");
    dma_cmd(DUMP_AREA, CMD_DUMP_DATA);
    CHECK_EQ(s_mem[DUMP_AREA + 0], 0225, "DUMP word 0 = parameter control low byte from IOX+1");
    CHECK_EQ(s_mem[DUMP_AREA + 1], 0052, "DUMP word 1 = sync/address low byte from IOX+3");
    CHECK_EQ(rd(RDMA), DUMP_AREA, "IOX+14 = the DUMP address");
    end();
}

/* IOX+4: named "write character length" but handled as a READ that returns 0
 * and sets the character length register to 0 (device_hdlc.c:310). A WRITE
 * to IOX+4 does nothing. */
static void test_iox4_quirk(void)
{
    begin("iox4_quirk");
    put_params(PARAM_BLOCK, 0, 0, 0347, 0, 0, 0200, 0);
    dma_cmd(PARAM_BLOCK, CMD_INITIALIZE); /* character length 0347 */
    wr(WCHL, 0);
    dma_cmd(DUMP_AREA, CMD_DUMP_DATA);
    CHECK_EQ(s_mem[DUMP_AREA + 2], 0347, "a WRITE to IOX+4 leaves character length 0347");
    CHECK_EQ(rd(WCHL), 0, "a READ of IOX+4 returns 0");
    dma_cmd(DUMP_AREA, CMD_DUMP_DATA);
    CHECK_EQ(s_mem[DUMP_AREA + 2], 0, "a READ of IOX+4 clears character length to 0");
    end();
}

/* IOX+7 writes the transmitter control byte, IOX+6 reads it back with bit 7
 * (TERR, read-only) forced to the chip's value (0). */
static void test_iox7_iox6(void)
{
    begin("iox7_iox6");
    wr(WTCR, 0177777);
    CHECK_EQ(rd(RTSR), 0177, "IOX+6 after IOX+7=177777: 000177 (bit 7 read-only 0)");
    wr(WTCR, 0000020);
    CHECK_EQ(rd(RTSR), 0020, "IOX+6 after IOX+7=000020");
    dma_cmd(DUMP_AREA, CMD_DUMP_DATA);
    CHECK_EQ(s_mem[DUMP_AREA + 4], 0020, "DUMP word 4 = transmitter status byte");
    /* Start of message (bit 0) clears an underrun; underrun is never set, so
     * the transmit transfer status stays at TBMT only. */
    wr(WTCR, 0000001);
    CHECK_EQ(rd(RTSR), 0001, "IOX+6 after IOX+7 start of message");
    CHECK_EQ(rd(RTTS), TS_TBMT, "underrun bit 1 is 0 after start of message");
    /* DMA DEVICE CLEAR resets the transmitter control byte, so the IOX+7 write
     * SINTRAN makes before its DEVICE CLEAR (recorded SINTRAN K boot: IOX+7
     * <= 000020, then IOX+17 <= 000020) does not survive it. */
    wr(WTCR, 0000020);
    dma_cmd(0, CMD_DEVICE_CLEAR);
    CHECK_EQ(rd(RTSR), 0, "IOX+6 = 0 after DMA DEVICE CLEAR");
    end();
}

/* IOX+5 (programmed-I/O transmit byte) drops TBMT. Programmed I/O is not
 * emulated (com5025-removal.md, "Known effect"): nothing takes the byte, so
 * TBMT stays 0 even with the transmitter enabled, until a reset. */
static void test_iox5_tbmt(void)
{
    begin("iox5_tbmt");
    wr(WTDR, 0101);
    CHECK_EQ(rd(RTTS), 0, "TBMT (IOX+12 bit 0) drops on an IOX+5 write");
    ticks(1000);
    CHECK_EQ(rd(RTTS), 0, "TBMT stays 0 while the transmitter is not enabled");
    wr(WTTC, TC_TXE);
    CHECK_EQ(rd(RTTS), TS_TX_ACTIVE, "TXE on, buffer still full: IOX+12 = 000004");
    ticks(625);
    CHECK_EQ(rd(RTTS), TS_TX_ACTIVE, "no programmed-I/O transmitter: TBMT stays 0, 000004");
    CHECK_EQ(s_dev->interruptBits, 0, "no interrupt without enables");
    end();
}

/* TBMT interrupt: enabling TBMT IE at IOX+13 does not interrupt by itself; the
 * level 12 check runs on IOX+11 writes (device_hdlc.c:469). */
static void test_tbmt_level12(void)
{
    begin("tbmt_level12");
    wr(WTTC, TC_TBMT_IE);
    CHECK_EQ(level(12), 0, "IOX+13 TBMT IE alone raises no level 12");
    wr(WRTC, 0);
    CHECK_EQ(level(12), 1, "an IOX+11 write with TBMT=1 and TBMT IE raises level 12");
    CHECK_EQ(ident(12), IDENT_CARD1, "IDENT 12 answers 0150");
    CHECK_EQ(level(12), 0, "IDENT 12 drops the request");
    wr(WRTC, 0);
    CHECK_EQ(level(12), 0, "IDENT cleared TBMT IE, so the next IOX+11 raises nothing");
    wr(WTTC, TC_TBMT_IE);
    wr(WTDR, 0);
    wr(WRTC, 0);
    CHECK_EQ(level(12), 0, "TBMT=0 after IOX+5: IOX+11 raises nothing");
    end();
}

/* Transmitter active (IOX+12 bit 2) follows the IOX+13 enable. */
static void test_tx_active(void)
{
    begin("tx_active");
    wr(WTTC, TC_TXE);
    CHECK_EQ(rd(RTTS), TS_TBMT | TS_TX_ACTIVE, "IOX+13 TXE=1: IOX+12 = 000005");
    wr(WTTC, 0);
    CHECK_EQ(rd(RTTS), TS_TBMT, "IOX+13 TXE=0: IOX+12 = 000001");
    end();
}

/* Request to send -> clear to send -> ready for sending (IOX+12 bit 6), and
 * the modem-change level 12. RTS goes out only with signal detect from the
 * line (device_hdlc.c hdlc_update_rqts). */
static void test_rts_cts(void)
{
    begin("rts_cts");
    wr(WTTC, TC_RTS | TC_TXE);
    CHECK_EQ(rd(RTTS), TS_TBMT | TS_TX_ACTIVE, "RTS without carrier: no ready-for-sending");
    wr(WTTC, 0);
    connect_line();
    CHECK_EQ(rd(RRTS), RS_SD | RS_DSR, "carrier: IOX+10 = 000140 (SD + DSR)");
    wr(WTTC, TC_RTS | TC_MODEM_IE);
    CHECK_EQ(level(12), 1, "RTS -> CTS with modem IE raises level 12");
    CHECK_EQ(rd(RTTS), TS_TBMT | TS_RFS, "IOX+12 = 000101 (TBMT + ready for sending)");
    CHECK_EQ(ident(12), IDENT_CARD1, "IDENT 12 answers 0150");
    wr(WTTC, TC_MODEM_IE);
    CHECK_EQ(level(12), 1, "RTS off -> CTS off raises level 12 again");
    CHECK_EQ(rd(RTTS), TS_TBMT, "IOX+12 = 000001 after RTS off");
    (void)ident(12);
    wr(WTTC, TC_TXE);
    CHECK_EQ(rd(RTTS), TS_TBMT | TS_TX_ACTIVE | TS_RFS,
             "transmitter active also raises RTS: IOX+12 = 000105");
    wr(WTTC, TC_TXE | TC_HALF_DUPLEX);
    CHECK_EQ(rd(RTTS), TS_TBMT | TS_TX_ACTIVE, "half duplex holds RTS off: IOX+12 = 000005");
    end();
}

/* DTR (IOX+11 bit 6) loops back as DSR (IOX+10 bit 6); with modem IE that is a
 * level 13. */
static void test_dtr_dsr(void)
{
    begin("dtr_dsr");
    wr(WRTC, RC_DTR | RC_MODEM_IE);
    CHECK_EQ(level(13), 1, "DTR -> DSR with modem IE raises level 13");
    CHECK_EQ(rd(RRTS), RS_DSR, "IOX+10 = 000100 (DSR)");
    CHECK_EQ(ident(13), IDENT_CARD1, "IDENT 13 answers 0150");
    wr(WRTC, RC_DTR);
    CHECK_EQ(level(13), 0, "no change, no level 13");
    wr(WRTC, 0);
    CHECK_EQ(rd(RRTS), 0, "DTR off: IOX+10 = 000000");
    end();
}

/* Maintenance (IOX+11 bit 5): the card clears itself and forces RTS. The
 * programmed-I/O loopback into the receiver data register is not emulated
 * (com5025-removal.md, "Known effect"): IOX+0 reads 0 and TBMT stays 0 after
 * an IOX+5 write. */
static void test_maintenance_loopback(void)
{
    begin("maintenance_loopback");
    wr(WTTC, TC_TXE);
    wr(WRTC, RC_DEVCLEAR_MAINT | RC_RXE | RC_DTR);
    CHECK_EQ(rd(RTTS), TS_TBMT | TS_RFS,
             "device clear: TXE gone, RTS forced -> ready for sending: IOX+12 = 000101");
    CHECK_EQ(rd(RRTS), 0, "device clear wiped the other IOX+11 bits (no DTR->DSR)");
    wr(WTTC, TC_TXE);
    wr(WTDR, 0101);
    ticks(625);
    CHECK_EQ(rd(RRDR), 0, "no loopback: IOX+0 reads 0 after an IOX+5 write");
    CHECK_EQ(rd(RTTS), TS_TX_ACTIVE | TS_RFS, "byte not taken, TBMT stays 0: 000104");
    wr(WTDR, 0176);
    ticks(625);
    CHECK_EQ(rd(RRDR), 0, "no loopback: IOX+0 still 0");
    CHECK_EQ(rd(RTTS) & TS_TBMT, 0, "TBMT still 0 while the first byte shifts out");
    ticks(625 * 10);
    CHECK_EQ(rd(RRDR), 0, "no loopback of 0x7E: IOX+0 still 0");
    CHECK_EQ(rd(RTTS), TS_TX_ACTIVE | TS_RFS, "second byte not taken, TBMT stays 0: 000104");
    /* A second bit-5 write while in maintenance does not clear the card again. */
    wr(WRTC, RC_DEVCLEAR_MAINT | RC_DTR);
    CHECK_EQ(rd(RRTS), RS_DSR, "second maintenance write keeps DTR (no clear): DSR");
    /* Writing 0 leaves maintenance; RTS follows the normal rule again (no carrier). */
    wr(WRTC, 0);
    wr(WTTC, 0);
    CHECK_EQ(rd(RTTS), 0, "out of maintenance, no carrier: RTS drops (TBMT still 0)");
    end();
}

/* ======================================================================== */
/* DMA commands                                                             */
/* ======================================================================== */

static void test_dma_initialize(void)
{
    begin("dma_initialize");
    put_params(BANK(1) + PARAM_BLOCK, 0201, 0176, 0347, 3, 1, 0144, 0);
    dma_cmd(PARAM_BLOCK, CMD_INITIALIZE | 1);
    CHECK_EQ(s_mem[BANK(1) + PARAM_BLOCK + 6], 0102164, "checksum 0 -> 0102164 written back");
    CHECK_EQ(s_mem[PARAM_BLOCK + 6], 0, "nothing written in bank 0");
    CHECK_EQ(rd(RDCR), 0, "IOX+16 = 0 after the command ran");
    dma_cmd(DUMP_AREA, CMD_DUMP_DATA | 1);
    CHECK_EQ(s_mem[BANK(1) + DUMP_AREA + 0], 0201, "DUMP: parameter control from INITIALIZE");
    CHECK_EQ(s_mem[BANK(1) + DUMP_AREA + 1], 0176, "DUMP: sync/address from INITIALIZE");
    CHECK_EQ(s_mem[BANK(1) + DUMP_AREA + 2], 0347, "DUMP: character length from INITIALIZE");
    /* Displacements and max length land in DMA registers 5, 6, 7. */
    s_mem[BANK(1) + DUMP_AREA + 0100] = 5;
    s_mem[BANK(1) + DUMP_AREA + 0101] = 3;
    dma_cmd(DUMP_AREA + 0100, CMD_DUMP_REGS | 1);
    CHECK_EQ(s_mem[BANK(1) + DUMP_AREA + 0102], 3, "DMA register 5 = displacement 1");
    CHECK_EQ(s_mem[BANK(1) + DUMP_AREA + 0103], 1, "DMA register 6 = displacement 2");
    CHECK_EQ(s_mem[BANK(1) + DUMP_AREA + 0104], 0144, "DMA register 7 = max block length");

    /* A non-zero checksum word is left alone. */
    put_params(PARAM_BLOCK, 0, 0, 0, 0, 0, 0200, 012345);
    dma_cmd(PARAM_BLOCK, CMD_INITIALIZE);
    /* D=0 on INITIALIZE reuses the last bank (1), so the block read is bank 1's. */
    CHECK_EQ(s_mem[PARAM_BLOCK + 6], 012345, "bank 0 block untouched (D=0 reused bank 1)");
    CHECK_EQ(s_mem[BANK(1) + PARAM_BLOCK + 6], 0102164, "bank 1 checksum stays 0102164");
    end();

    begin("dma_initialize_address0");
    put_params(0, 0, 0, 0, 0, 0, 0200, 0);
    dma_cmd(0, CMD_INITIALIZE);
    CHECK_EQ(s_mem[6], 0, "INITIALIZE at physical address 0 is ignored: no write-back");
    CHECK_EQ(rd(RDCR), 0, "IOX+16 = 0");
    end();
}

static void test_dma_dump_data_module(void)
{
    begin("dma_dump_data_module");
    put_params(PARAM_BLOCK, 0211, 0122, 0340, 0, 0, 0200, 0);
    dma_cmd(PARAM_BLOCK, CMD_INITIALIZE);
    wr(WTCR, 0000003);
    for (uint32_t i = 0; i < 6; i++)
    {
        s_mem[DUMP_AREA + i] = 0177777;
    }
    dma_cmd(DUMP_AREA, CMD_DUMP_DATA);
    CHECK_EQ(s_mem[DUMP_AREA + 0], 0211, "DUMP word 0: parameter control");
    CHECK_EQ(s_mem[DUMP_AREA + 1], 0122, "DUMP word 1: sync/address");
    CHECK_EQ(s_mem[DUMP_AREA + 2], 0340, "DUMP word 2: character length");
    CHECK_EQ(s_mem[DUMP_AREA + 3], 0, "DUMP word 3: receiver status (nothing received)");
    CHECK_EQ(s_mem[DUMP_AREA + 4], 0003, "DUMP word 4: transmitter status");
    CHECK_EQ(s_mem[DUMP_AREA + 5], 0177777, "DUMP writes exactly 5 words");
    CHECK_EQ(rd(RDCR), 0, "IOX+16 = 0 after DUMP");

    /* After a received frame the receiver status (RSOM+REOM = 3) is dumped and
     * OR'ed into the low byte of IOX+10; the dump reads it to clear like IOX+2. */
    put_rx_list2(0);
    dma_cmd(RX_LIST, CMD_RX_START);
    receive_frame_via_modem();
    ticks(SETTLE);
    (void)rd(RRTS);
    dma_cmd(DUMP_AREA, CMD_DUMP_DATA);
    CHECK_EQ(s_mem[DUMP_AREA + 3], 0003, "DUMP word 3 after a frame: RSOM+REOM = 000003");
    CHECK_EQ(rd(RRTS) & 0377u, RS_DATA_AVAIL | RS_STATUS_AVAIL | RS_RX_ACTIVE | RS_SYNC_FLAG,
             "IOX+10 low byte after DUMP: 000017 (status 3 OR'ed in)");
    dma_cmd(DUMP_AREA, CMD_DUMP_DATA);
    CHECK_EQ(s_mem[DUMP_AREA + 3], 0001, "second DUMP: REOM was cleared by the first: 000001");
    end();
}

static void test_dma_load_dump_registers(void)
{
    begin("dma_load_dump_registers");
    s_mem[DUMP_AREA + 0] = 040; /* first register */
    s_mem[DUMP_AREA + 1] = 2;   /* count */
    s_mem[DUMP_AREA + 2] = 012345;
    s_mem[DUMP_AREA + 3] = 054321;
    dma_cmd(DUMP_AREA, CMD_LOAD_REGS);
    s_mem[DUMP_AREA + 010] = 040;
    s_mem[DUMP_AREA + 011] = 2;
    dma_cmd(DUMP_AREA + 010, CMD_DUMP_REGS);
    CHECK_EQ(s_mem[DUMP_AREA + 012], 012345, "LOAD then DUMP register 040");
    CHECK_EQ(s_mem[DUMP_AREA + 013], 054321, "LOAD then DUMP register 041");
    /* First 0, count 0: the 16 bit-slice registers (0..15 in this model). */
    s_mem[DUMP_AREA + 020] = 0;
    s_mem[DUMP_AREA + 021] = 0;
    dma_cmd(DUMP_AREA + 020, CMD_DUMP_REGS);
    CHECK_EQ(s_mem[DUMP_AREA + 022], 0, "bit slice dump word 0");
    CHECK_EQ(s_mem[DUMP_AREA + 041], 017, "bit slice dump word 15");
    end();
}

/* Load/Dump and Initialize "is started by first writing the least significant 16 bits of a buffer
 * address to the interface (IOX GP + 15 (octal)) and then writing the two most significant buffer
 * address bits (bank bits) together with the command bits" (ND-12.018.01 A.5.2): bank bits 0 mean
 * bank 0. The card kept the bank of the command before when they were 0, so TPE HDLC-MEGALIN-D00
 * RUN DMA did its LOAD in bank 0 from bank 7 after a DUMP there and failed words 305-337 of every
 * block (was BUGS.md H2). */
static void test_dma_load_dump_bank_zero(void)
{
    begin("dma_load_dump_bank_zero");
    s_mem[BANK(1) + DUMP_AREA + 0] = 040; /* first register */
    s_mem[BANK(1) + DUMP_AREA + 1] = 1;   /* count */
    s_mem[BANK(1) + DUMP_AREA + 2] = 01234;
    dma_cmd(DUMP_AREA, CMD_LOAD_REGS | 1);
    s_mem[DUMP_AREA + 0] = 040;
    s_mem[DUMP_AREA + 1] = 1;
    s_mem[DUMP_AREA + 2] = 0;
    dma_cmd(DUMP_AREA, CMD_DUMP_REGS);
    CHECK_EQ(s_mem[DUMP_AREA + 2], 01234, "DUMP with bank bits 0 went to bank 0");
    end();
}

/* DEVICE CLEAR (command 0) forgets a pending transmit list. */
static void test_dma_device_clear(void)
{
    begin("dma_device_clear");
    connect_line();
    initialize_default();
    put_bytes(TX_BUF, PAYLOAD, PAYLOAD_LEN);
    put_entry(TX_LIST, KEY_TO_SEND | KEY_RSOM | KEY_REOM, PAYLOAD_LEN, TX_BUF);
    s_mem[TX_LIST + 4] = 0;
    dma_cmd(TX_LIST, CMD_TX_START);
    dma_cmd(0, CMD_DEVICE_CLEAR);
    wr(WTTC, TC_TXE | TC_TXDMA);
    ticks(SETTLE);
    uint8_t out[64];
    CHECK_EQ(take_sent(out, 64), 0, "DEVICE CLEAR after TRANSMITTER START: nothing sent");
    CHECK_EQ(s_mem[TX_LIST], KEY_TO_SEND | KEY_RSOM | KEY_REOM, "list entry not marked sent");
    CHECK_EQ(rd(RDCR), 0, "IOX+16 = 0");
    end();
}

/* ======================================================================== */
/* Receive                                                                  */
/* ======================================================================== */

/* Note on bit 4 (DMA module request) of IOX+10 and IOX+12: the read clears it
 * BEFORE it takes the value (device_hdlc.c:320 and :340), so no IOX read ever
 * returns it set, although it gates the level 12/13 interrupts. Pinned as it
 * is; the recorded SINTRAN K boot agrees (RRTS 0x034D, RTTS 0x0F45).
 *
 * A full frame through the modem callback lands in the first buffer with the
 * right key, byte count and status, and raises level 13. */
static void test_rx_frame(void)
{
    begin("rx_frame");
    initialize_default();
    put_rx_list2(0);
    wr(WRTC, RC_RXE | RC_RXDMA | RC_DMA_IE | RC_FRAME_END_IE);
    dma_cmd(RX_LIST, CMD_RX_START);
    CHECK_EQ(rd(RDCR), 0, "IOX+16 = 0 after RECEIVER START");
    CHECK_EQ(rd(RRTS), RS_RX_ACTIVE, "RECEIVER START: IOX+10 = 000004 (receiver active)");
    receive_frame_via_modem();
    ticks(SETTLE);
    CHECK_EQ(s_mem[RX_LIST + 0], KEY_FULL_RX | KEY_RSOM | KEY_REOM,
             "entry 0 key = 001403 (full, RSOM+REOM)");
    CHECK_EQ(s_mem[RX_LIST + 1], PAYLOAD_LEN, "entry 0 byte count = 5 (without FCS)");
    for (int i = 0; i < PAYLOAD_LEN; i++)
    {
        CHECK_EQ(mem_byte(RX_BUF0, i), PAYLOAD[i], "received byte in buffer 0");
    }
    CHECK_EQ(s_mem[RX_BUF0 + 3], 0, "nothing written past the frame");
    CHECK_EQ(s_mem[RX_LIST + 4], KEY_EMPTY_RX, "entry 1 still empty");
    CHECK_EQ(level(13), 1, "frame end with DMA IE + frame end IE raises level 13");
    CHECK_EQ(rd(RRTS),
             RS_FRAME_END | RS_BLOCK_END | RS_SYNC_FLAG | RS_RX_ACTIVE | RS_DATA_AVAIL,
             "IOX+10 after one frame = 001415 (bit 4 cleared by the read itself)");
    CHECK_EQ(rd(RRTS), RS_SYNC_FLAG | RS_RX_ACTIVE | RS_DATA_AVAIL,
             "IOX+10 read again = 000015 (bits 8-14 and DMA request cleared by the read)");
    CHECK_EQ(ident(13), IDENT_CARD1, "IDENT 13 answers 0150");
    CHECK_EQ(rd(RRSR), 0003, "IOX+2 after a frame = 000003 (RSOM+REOM)");
    CHECK_EQ(rd(RRSR), 0001, "IOX+2 again = 000001 (the read cleared REOM)");

    /* Second frame goes to buffer 1 through the bridge entry point. */
    receive_frame_via_bridge();
    ticks(SETTLE);
    CHECK_EQ(s_mem[RX_LIST + 4], KEY_FULL_RX | KEY_RSOM | KEY_REOM, "entry 1 filled");
    CHECK_EQ(s_mem[RX_LIST + 5], PAYLOAD_LEN, "entry 1 byte count");
    CHECK_EQ(mem_byte(RX_BUF1, 2), 0x7Eu, "escaped 0x7E de-stuffed into buffer 1");
    /* The list is now used up: list empty, receiver stopped. */
    CHECK_EQ(rd(RRTS),
             RS_LIST_EMPTY | RS_FRAME_END | RS_BLOCK_END | RS_SYNC_FLAG | RS_DATA_AVAIL,
             "IOX+10 after the last buffer = 005411 (list empty, receiver no longer active)");
    end();
}

/* A frame with a bad FCS is dropped: no buffer is used. */
static void test_rx_bad_fcs(void)
{
    begin("rx_bad_fcs");
    initialize_default();
    put_rx_list2(0);
    dma_cmd(RX_LIST, CMD_RX_START);
    uint8_t frame[32];
    int n = build_frame(PAYLOAD, PAYLOAD_LEN, frame);
    frame[1] ^= 1u;
    hdlc_bridge_inject_rx(s_dev, frame, n);
    ticks(SETTLE);
    CHECK_EQ(s_mem[RX_LIST + 0], KEY_EMPTY_RX, "bad FCS: entry 0 stays empty");
    CHECK_EQ(rd(RRTS), RS_RX_ACTIVE, "bad FCS: IOX+10 = 000004");
    end();
}

/* Receiver active gate: bytes are dropped while IOX+10 bit 2 is 0. */
static void test_rx_gate(void)
{
    begin("rx_gate");
    initialize_default();
    put_rx_list2(0);
    receive_frame_via_modem(); /* receiver not active: dropped */
    receive_frame_via_bridge();
    dma_cmd(RX_LIST, CMD_RX_START);
    ticks(SETTLE * 3);
    CHECK_EQ(s_mem[RX_LIST + 0], KEY_EMPTY_RX, "bytes sent before RECEIVER START were dropped");
    CHECK_EQ(rd(RRTS), RS_RX_ACTIVE, "receiver active after RECEIVER START");

    /* RXE 1 -> 0 at IOX+11. Today this does NOT clear receiver active: the chip
     * only resets its RXACT pin, which DMA reception never raised, so no change
     * reaches IOX+10 (com5025-removal.md says it drops; it does not). */
    wr(WRTC, RC_RXE | RC_RXDMA);
    wr(WRTC, RC_RXDMA);
    CHECK_EQ(rd(RRTS), RS_RX_ACTIVE, "RXE 1->0 leaves IOX+10 bit 2 set (today)");

    /* One-entry list: the frame fills it, list empty clears receiver active. */
    put_entry(RX_LIST, KEY_EMPTY_RX, 0, RX_BUF0);
    s_mem[RX_LIST + 4] = 0;
    dma_cmd(RX_LIST, CMD_RX_START);
    receive_frame_via_modem();
    ticks(SETTLE);
    CHECK_EQ(s_mem[RX_LIST + 0], KEY_FULL_RX | KEY_RSOM | KEY_REOM, "frame in the only buffer");
    CHECK_EQ(rd(RRTS) & RS_RX_ACTIVE, 0, "list empty: receiver active 0");
    put_entry(RX_LIST + 010, KEY_EMPTY_RX, 0, RX_BUF1);
    s_mem[RX_LIST + 014] = 0;
    receive_frame_via_modem(); /* dropped: receiver not active */
    dma_cmd(RX_LIST + 010, CMD_RX_CONTINUE);
    CHECK_EQ(rd(RRTS), RS_RX_ACTIVE | RS_SYNC_FLAG | RS_DATA_AVAIL,
             "RECEIVER CONTINUE sets receiver active again: 000015");
    ticks(SETTLE * 2);
    CHECK_EQ(s_mem[RX_LIST + 010], KEY_EMPTY_RX, "frame sent while stopped was dropped");
    receive_frame_via_modem();
    ticks(SETTLE);
    CHECK_EQ(s_mem[RX_LIST + 010], KEY_FULL_RX | KEY_RSOM | KEY_REOM,
             "frame after RECEIVER CONTINUE received");
    end();
}

/* Status available (level 13 through status-available IE): once per arming.
 * It rises on the first frame after an IOX+2 read or an RXE fall, not on later
 * frames. In DMA mode the bit itself is cleared at once (it never shows in
 * IOX+10); only the interrupt is seen. */
static void test_rx_status_available(void)
{
    begin("rx_status_available");
    initialize_default();
    for (uint32_t i = 0; i < 8; i++)
    {
        put_entry(RX_LIST + i * 4, KEY_EMPTY_RX, 0, RX_BUF0 + i * 0100);
    }
    s_mem[RX_LIST + 040] = 0;
    dma_cmd(RX_LIST, CMD_RX_START);
    wr(WRTC, RC_RXE | RC_RXDMA | RC_STATUS_AVAIL_IE);
    receive_frame_via_modem();
    ticks(SETTLE);
    CHECK_EQ(level(13), 1, "frame 1: status available raises level 13");
    CHECK_EQ(rd(RRTS) & RS_STATUS_AVAIL, 0, "status available bit not visible in DMA mode");
    CHECK_EQ(ident(13), IDENT_CARD1, "IDENT 13");
    wr(WRTC, RC_RXE | RC_RXDMA | RC_STATUS_AVAIL_IE); /* IDENT cleared the IE */
    receive_frame_via_modem();
    ticks(SETTLE);
    CHECK_EQ(s_mem[RX_LIST + 4], KEY_FULL_RX | KEY_RSOM | KEY_REOM, "frame 2 received");
    CHECK_EQ(level(13), 0, "frame 2 with no IOX+2 read between: no level 13");
    (void)rd(RRSR);
    receive_frame_via_modem();
    ticks(SETTLE);
    CHECK_EQ(level(13), 1, "frame 3 after an IOX+2 read: level 13 again");
    (void)ident(13);
    /* RXE fall clears end of message too. */
    wr(WRTC, RC_RXDMA);
    wr(WRTC, RC_RXE | RC_RXDMA | RC_STATUS_AVAIL_IE);
    receive_frame_via_modem();
    ticks(SETTLE);
    CHECK_EQ(s_mem[RX_LIST + 014], KEY_FULL_RX | KEY_RSOM | KEY_REOM, "frame 4 received");
    CHECK_EQ(level(13), 1, "frame 4 after an RXE fall: level 13 again");
    /* Without the IE nothing is raised. */
    (void)ident(13);
    (void)rd(RRSR);
    wr(WRTC, RC_RXE | RC_RXDMA);
    receive_frame_via_modem();
    ticks(SETTLE);
    CHECK_EQ(level(13), 0, "status available with IE off: no level 13");
    end();
}

/* ======================================================================== */
/* Transmit                                                                 */
/* ======================================================================== */

static void test_tx_frame(void)
{
    begin("tx_frame");
    connect_line();
    initialize_default();
    put_bytes(TX_BUF, PAYLOAD, PAYLOAD_LEN);
    put_entry(TX_LIST, KEY_TO_SEND | KEY_RSOM | KEY_REOM, PAYLOAD_LEN, TX_BUF);
    s_mem[TX_LIST + 4] = 0;
    dma_cmd(TX_LIST, CMD_TX_START);
    CHECK_EQ(rd(RDCR), 0, "IOX+16 = 0 after TRANSMITTER START");
    ticks(SETTLE);
    uint8_t out[64];
    CHECK_EQ(take_sent(out, 64), 0, "nothing sent before IOX+13 enables TXE + DMA");
    wr(WTTC, TC_TXE | TC_TXDMA | TC_DMA_IE | TC_FRAME_END_IE);
    ticks(9);
    CHECK_EQ(take_sent(out, 64), 0, "nothing sent in the first 9 ticks");
    ticks(1);
    uint8_t expect[32];
    int en = build_frame(PAYLOAD, PAYLOAD_LEN, expect);
    int n = take_sent(out, 64);
    CHECK_EQ(n, en, "frame length on the line (flags, stuffing, FCS)");
    for (int i = 0; i < n && i < en; i++)
    {
        CHECK_EQ(out[i], expect[i], "frame byte on the line");
    }
    CHECK_EQ(s_mem[TX_LIST], KEY_SENT | KEY_RSOM | KEY_REOM, "entry key = 002403 (sent)");
    CHECK_EQ(level(12), 1, "transmission finished with DMA IE raises level 12");
    CHECK_EQ(rd(RTTS),
             TS_TX_FINISHED | TS_LIST_END | TS_FRAME_END | TS_BLOCK_END | TS_RFS | TS_TBMT |
                 TS_TX_ACTIVE,
             "IOX+12 after the frame = 007505 (carrier: TXA -> RTS -> CTS -> RFS)");
    CHECK_EQ(rd(RTTS), TS_TBMT | TS_TX_ACTIVE | TS_RFS, "IOX+12 read again = 000105");
    CHECK_EQ(ident(12), IDENT_CARD1, "IDENT 12 answers 0150");
    ticks(SETTLE);
    CHECK_EQ(take_sent(out, 64), 0, "the frame is sent once");
    end();
}

/* The largest frame the receiver takes (HDLC_MAX_FRAME_SIZE - 2 = 1022 bytes),
 * every byte 0x7E, so every byte goes on the line as 0x7D 0x5E: 2049 line
 * bytes or more. The line bytes once had to fit HDLC_MAX_FRAME_SIZE + 10 =
 * 1034 bytes; a frame needing more was dropped without a word while its block
 * was still marked sent. Seen with random data in the nd100x <-> LOKI test:
 * a 1021-byte frame needed 1036 line bytes and never left. */
static void test_tx_largest_frame_stuffed(void)
{
    begin("tx_largest_frame_stuffed");
    connect_line();
    initialize_default();
    enum { BIG = HDLC_MAX_FRAME_SIZE - 2 };
    static uint8_t big[BIG];
    memset(big, 0x7E, sizeof big);
    put_bytes(TX_BUF, big, BIG);
    put_entry(TX_LIST, KEY_TO_SEND | KEY_RSOM | KEY_REOM, BIG, TX_BUF);
    s_mem[TX_LIST + 4] = 0;
    dma_cmd(TX_LIST, CMD_TX_START);
    wr(WTTC, TC_TXE | TC_TXDMA | TC_DMA_IE | TC_FRAME_END_IE);
    ticks(SETTLE);
    static uint8_t out[2 * BIG + 16];
    static uint8_t expect[2 * BIG + 16];
    int en = build_frame(big, BIG, expect);
    int n = take_sent(out, (int)sizeof out);
    CHECK_EQ(n, en, "largest frame, all bytes escaped: length on the line");
    int same = 0;
    for (int i = 0; i < n && i < en; i++)
    {
        same += (out[i] == expect[i]) ? 1 : 0;
    }
    CHECK_EQ(same, en, "largest frame, all bytes escaped: bytes on the line");
    CHECK_EQ(s_mem[TX_LIST], KEY_SENT | KEY_RSOM | KEY_REOM, "entry key = 002403 (sent)");
    end();
}

/* Two frames, the first in two blocks (RSOM on the first, REOM on the second). */
static void test_tx_two_blocks(void)
{
    begin("tx_two_blocks");
    connect_line();
    initialize_default();
    put_bytes(TX_BUF, PAYLOAD, 3);
    put_bytes(TX_BUF + 0100, PAYLOAD + 3, 2);
    put_bytes(TX_BUF + 0200, PAYLOAD, 1);
    put_entry(TX_LIST + 0, KEY_TO_SEND | KEY_RSOM, 3, TX_BUF);
    put_entry(TX_LIST + 4, KEY_TO_SEND | KEY_REOM, 2, TX_BUF + 0100);
    put_entry(TX_LIST + 010, KEY_TO_SEND | KEY_RSOM | KEY_REOM, 1, TX_BUF + 0200);
    s_mem[TX_LIST + 014] = 0;
    wr(WTTC, TC_TXE | TC_TXDMA);
    dma_cmd(TX_LIST, CMD_TX_START);
    ticks(SETTLE);
    uint8_t out[64];
    uint8_t expect[64];
    int en = build_frame(PAYLOAD, PAYLOAD_LEN, expect);
    en += build_frame(PAYLOAD, 1, expect + en);
    int n = take_sent(out, 64);
    CHECK_EQ(n, en, "two frames on the line");
    for (int i = 0; i < n && i < en; i++)
    {
        CHECK_EQ(out[i], expect[i], "byte on the line");
    }
    CHECK_EQ(s_mem[TX_LIST + 0], KEY_SENT | KEY_RSOM, "block 0 marked sent");
    CHECK_EQ(s_mem[TX_LIST + 4], KEY_SENT | KEY_REOM, "block 1 marked sent");
    CHECK_EQ(s_mem[TX_LIST + 010], KEY_SENT | KEY_RSOM | KEY_REOM, "block 2 marked sent");
    CHECK_EQ(level(12), 0, "no DMA IE: no level 12");
    end();
}

/* Separate bank latches for receive and transmit (device_hdlc.c:520). */
static void test_bank_latches(void)
{
    begin("bank_latches");
    connect_line();
    initialize_default();
    put_bytes(BANK(4) + TX_BUF, PAYLOAD, PAYLOAD_LEN);
    put_entry(BANK(4) + TX_LIST, KEY_TO_SEND | KEY_RSOM | KEY_REOM, PAYLOAD_LEN,
              BANK(4) + TX_BUF);
    put_rx_list2(0);
    put_rx_list2(4);
    wr(WTTC, TC_TXE | TC_TXDMA);
    dma_cmd(TX_LIST, CMD_TX_START | 4);
    ticks(SETTLE);
    CHECK_EQ(s_mem[BANK(4) + TX_LIST], KEY_SENT | KEY_RSOM | KEY_REOM, "TX D=4 used bank 4");
    /* RECEIVER START with D=0 must use the receive latch (0), not bank 4. */
    dma_cmd(RX_LIST, CMD_RX_START);
    receive_frame_via_modem();
    ticks(SETTLE);
    CHECK_EQ(s_mem[RX_LIST], KEY_FULL_RX | KEY_RSOM | KEY_REOM, "RX D=0 used bank 0");
    CHECK_EQ(s_mem[BANK(4) + RX_LIST], KEY_EMPTY_RX, "bank 4 receive list untouched");
    /* TRANSMITTER START with D=0 reuses the transmit latch (4). */
    put_entry(BANK(4) + TX_LIST, KEY_TO_SEND | KEY_RSOM | KEY_REOM, PAYLOAD_LEN,
              BANK(4) + TX_BUF);
    put_entry(TX_LIST, KEY_TO_SEND | KEY_RSOM | KEY_REOM, PAYLOAD_LEN, TX_BUF);
    wr(WTTC, TC_TXE | TC_TXDMA);
    dma_cmd(TX_LIST, CMD_TX_START);
    ticks(SETTLE);
    CHECK_EQ(s_mem[BANK(4) + TX_LIST], KEY_SENT | KEY_RSOM | KEY_REOM, "TX D=0 reused bank 4");
    CHECK_EQ(s_mem[TX_LIST], KEY_TO_SEND | KEY_RSOM | KEY_REOM, "bank 0 transmit list untouched");
    /* RECEIVER CONTINUE with D=4 latches 4 for receive. */
    dma_cmd(RX_LIST, CMD_RX_CONTINUE | 4);
    receive_frame_via_modem();
    ticks(SETTLE);
    CHECK_EQ(s_mem[BANK(4) + RX_LIST], KEY_FULL_RX | KEY_RSOM | KEY_REOM,
             "RX CONTINUE D=4 used bank 4");
    end();
}

/* ======================================================================== */
/* Sequence tests: the recorded SINTRAN K boot                               */
/* ======================================================================== */

/* Source of every step below: the recorded SINTRAN K boot - two nd100x
 * machines linked by HDLC over TCP, XMSG START-LINK, link reached Run; IOX log
 * of machine A (log lines cited as "rec:N"). Values were logged in hex; they
 * are octal here. Memory words the card reads (parameter block, lists, data)
 * are the ones the log printed; where the log does not show a word (the
 * INITIALIZE checksum, receive byte counts, what follows the fourth receive
 * entry) it is set to 0 and marked "not in the log". SINTRAN never touched
 * IOX +0, +1, +2, +4, +5, +6 in the recording. */

/* One step. op: 'R' read and compare (expect >= 0), 'W' write,
 * 'I' IDENT on level `value`, compare the answer with expect,
 * 'L' interrupt request on level `value` is expect (0/1). */
typedef struct
{
    char op;
    uint32_t reg;
    uint16_t value;
    int32_t expect;
    const char *source;
} IoxStep;

static void run_steps(const IoxStep *steps, size_t count)
{
    for (size_t i = 0; i < count; i++)
    {
        const IoxStep *s = &steps[i];
        switch (s->op)
        {
        case 'W':
            wr(s->reg, s->value);
            break;
        case 'R':
            CHECK_EQ(rd(s->reg), s->expect, s->source);
            break;
        case 'I':
            CHECK_EQ(ident(s->value), s->expect, s->source);
            break;
        case 'L':
            CHECK_EQ(level(s->value), s->expect, s->source);
            break;
        default:
            break;
        }
    }
}

#define NSTEPS(t) (sizeof(t) / sizeof((t)[0]))

/* Recorded memory (bank 0 and bank 4). */
#define REC_PARAM   0121376u            /* rec:22 0xA2FE  */
#define REC_RX_LIST 0121416u            /* rec:38 0xA30E  */
#define REC_TX_LIST (BANK(4) + 0152221u) /* rec:61 0x4D491 */
#define REC_TX_DATA (BANK(4) + 0152236u) /* rec:69 0x4D49E */

static const uint32_t REC_RX_BUF[4] = {
    BANK(5) + 032345u, /* rec:46-47  0x0005 0x34E5 */
    BANK(5) + 031654u, /* rec:119-120 0x0005 0x33AC */
    BANK(5) + 031163u, /* rec:188-189 0x0005 0x3273 */
    BANK(5) + 030472u, /* rec:257-258 0x0005 0x313A */
};

/* The frames of the recording: sent rec:87/156/225, received rec:112/181/250. */
static const uint8_t REC_FRAME[3][4] = {
    {0x01u, 0x3Fu, 0x00u, 0x64u},
    {0x01u, 0x73u, 0x00u, 0x64u},
    {0x09u, 0x01u, 0x00u, 0x64u},
};

static void rec_memory(void)
{
    /* rec:27-33 parameter block; checksum word not in the log (0). */
    put_params(REC_PARAM, 0, 0, 0, 0, 0, 01160, 0);
    for (uint32_t i = 0; i < 4; i++)
    {
        /* rec:45 key 0x0200; byte count not in the log (0). */
        put_entry(REC_RX_LIST + i * 4, KEY_EMPTY_RX, 0, REC_RX_BUF[i]);
    }
    s_mem[REC_RX_LIST + 16] = 0; /* after the fourth entry: not in the log */
}

/* rec:66-69 transmit entry 0x0403, 4 bytes at 0x4D49E; rec:74 next key 0. */
static void rec_tx_list(int frame)
{
    put_entry(REC_TX_LIST, KEY_TO_SEND | KEY_RSOM | KEY_REOM, 4, REC_TX_DATA);
    s_mem[REC_TX_LIST + 4] = 0;
    put_bytes(REC_TX_DATA, REC_FRAME[frame], 4);
}

// clang-format off
/* rec:2-35: card start-up and INITIALIZE. */
static const IoxStep SEQ_INIT[] = {
    {'R', RRTS, 0,      0000140, "rec:2 RRTS = 0x0060 (SD+DSR)"},
    {'W', WSAR, 000020, -1,      "rec:4 +3 <= 0x0010"},
    {'W', WTCR, 000020, -1,      "rec:5 +7 <= 0x0010"},
    {'W', WTTC, 000020, -1,      "rec:6 +13 <= 0x0010"},
    {'W', WDCR, 000020, -1,      "rec:8 +17 <= 0x0010 DEVICE CLEAR"},
    {'W', WTCR, 000002, -1,      "rec:11 +7 <= 0x0002"},
    {'W', WRTC, 000100, -1,      "rec:12 +11 <= 0x0040 DTR"},
    {'W', WRTC, 000140, -1,      "rec:14 +11 <= 0x0060 device clear/maintenance + DTR"},
    {'W', WDCR, 000140, -1,      "rec:17 +17 <= 0x0060 DEVICE CLEAR"},
    {'W', WRTC, 000100, -1,      "rec:20 +11 <= 0x0040 DTR"},
    {'W', WDMA, 0121376, -1,     "rec:22 +15 <= 0xA2FE"},
    {'W', WDCR, 000400, -1,      "rec:23 +17 <= 0x0100 INITIALIZE"},
    {'R', RDCR, 0,      0,       "rec:35 RDCR = 0"},
    {'L', 0,    12,     0,       "rec: no level 12 during start-up"},
    {'L', 0,    13,     0,       "rec: no level 13 during start-up"},
};

/* rec:36-58: receiver start, the modem-change level 13 and its status read. */
static const IoxStep SEQ_RX_SETUP[] = {
    {'W', WRTC, 000100, -1,      "rec:36 +11 <= 0x0040"},
    {'W', WDMA, 0121416, -1,     "rec:38 +15 <= 0xA30E"},
    {'W', WDCR, 001000, -1,      "rec:39 +17 <= 0x0200 RECEIVER START"},
    {'R', RDCR, 0,      0,       "rec:50 RDCR = 0"},
    {'L', 0,    13,     0,       "rec: no level 13 before the 0x03DC write"},
    {'W', WRTC, 001734, -1,      "rec:51 +11 <= 0x03DC"},
    {'L', 0,    13,     1,       "rec:53 level 13: RX modem status change"},
    {'I', 0,    13,     IDENT_CARD1, "rec:54 IDENT level 13"},
    /* rec:55 recorded 0x0044 (000104): signal detect lost by the device
     * clear, BUGS.md H6. Fixed: the clear keeps the line's carrier. */
    {'R', RRTS, 0,      0000144, "rec:55 RRTS = 000144 (RxActive SD DSR; recorded 000104 before H6)"},
    {'W', WRTC, 001734, -1,      "rec:57 +11 <= 0x03DC"},
    {'L', 0,    13,     0,       "rec: no level 13 after the second 0x03DC"},
};

/* rec:59-101 (also 128-170, 197-239): send one frame. The frame goes out on
 * the device ticks after the +13 write; the test runs them between the
 * two halves of this table. */
static const IoxStep SEQ_SEND_START[] = {
    {'W', WDMA, 0152221, -1,     "rec:59 +15 <= 0xD491"},
    {'W', WDCR, 002004, -1,      "rec:60 +17 <= 0x0404 TRANSMITTER START bank 4"},
    {'R', RDCR, 0,      0,       "rec:76 RDCR = 0"},
    {'W', WTTC, 001134, -1,      "rec:77 +13 <= 0x025C"},
};
static const IoxStep SEQ_SEND_DONE[] = {
    {'L', 0,    12,     1,       "rec:99 level 12: DMA TX"},
    {'I', 0,    12,     IDENT_CARD1, "rec:100 IDENT level 12"},
    {'R', RTTS, 0,      0007505, "rec:101 RTTS = 0x0F45"},
    {'L', 0,    12,     0,       "level 12 gone after IDENT"},
};

/* rec:104-127 (also 173-196, 242-265): a frame from the peer is received. */
static const IoxStep SEQ_RECEIVE_DONE[] = {
    {'L', 0,    13,     1,       "rec:114 level 13: DMA RX"},
    {'I', 0,    13,     IDENT_CARD1, "rec:123 IDENT level 13"},
    /* rec:124 recorded 0x034D (001515) without signal detect, BUGS.md H6. */
    {'R', RRTS, 0,      0001555, "rec:124 RRTS = 001555 (recorded 001515 before H6)"},
    {'W', WRTC, 001734, -1,      "rec:126 +11 <= 0x03DC"},
    {'L', 0,    13,     0,       "rec: no level 13 after the 0x03DC re-arm"},
};
// clang-format on

static void seq_start(const char *name)
{
    begin(name);
    rec_memory();
    connect_line(); /* rec:2: SD and DSR are up before SINTRAN's first read */
    run_steps(SEQ_INIT, NSTEPS(SEQ_INIT));
}

static void test_seq_init(void)
{
    seq_start("seq_init");
    CHECK_EQ(s_mem[REC_PARAM + 6], 0102164, "INITIALIZE wrote back the checksum 0102164");
    CHECK_EQ(rd(RTTS), TS_TBMT | TS_RFS,
             "after start-up: IOX+12 = 000101 (maintenance mode forces RTS -> CTS)");
    end();
}

static void test_seq_rx_setup(void)
{
    seq_start("seq_rx_setup");
    run_steps(SEQ_RX_SETUP, NSTEPS(SEQ_RX_SETUP));
    CHECK_EQ(s_mem[REC_RX_LIST], KEY_EMPTY_RX, "receive list untouched by RECEIVER START");
    end();
}

/* BUGS.md H6: the IOX+11 device clear (+11 = 000140 in SINTRAN's start-up)
 * resets the card, but signal detect, data set ready and ring indicator are
 * inputs from the line, which a card-side clear cannot change. After the clear
 * the card must show the modem's present line state again: on a connected
 * line +10 keeps signal detect (040) and the receiver set-up read is 000144.
 * On a line that never came up, signal detect stays 0. */
static void test_device_clear_keeps_carrier(void)
{
    seq_start("device_clear_keeps_carrier");
    CHECK_EQ(rd(RRTS) & (RS_SD | RS_DSR), RS_SD | RS_DSR,
             "after +11 = 000140 on a connected line: +10 still shows SD + DSR (000140)");
    end();

    seq_start("device_clear_keeps_carrier_rx_setup");
    wr(WRTC, 000100);
    wr(WDMA, 0121416);
    wr(WDCR, CMD_RX_START);
    wr(WRTC, 001734);
    CHECK_EQ(level(13), 1, "modem-change level 13 at receiver set-up");
    CHECK_EQ(ident(13), IDENT_CARD1, "IDENT level 13");
    CHECK_EQ(rd(RRTS), 0000144, "receiver set-up read: +10 = 000144 (RxActive SD DSR)");
    end();

    begin("device_clear_no_line");
    wr(WRTC, RC_DTR);
    wr(WRTC, RC_DEVCLEAR_MAINT | RC_DTR);
    CHECK_EQ(rd(RRTS) & RS_SD, 0, "no line: signal detect stays 0 after the device clear");
    end();
}

/* Send then receive, three times, as in the recording. */
static void test_seq_send_receive(void)
{
    seq_start("seq_send_receive");
    run_steps(SEQ_RX_SETUP, NSTEPS(SEQ_RX_SETUP));
    for (int f = 0; f < 3; f++)
    {
        rec_tx_list(f);
        run_steps(SEQ_SEND_START, NSTEPS(SEQ_SEND_START));
        ticks(SETTLE);
        uint8_t out[64];
        uint8_t expect[32];
        int en = build_frame(REC_FRAME[f], 4, expect);
        int n = take_sent(out, 64);
        CHECK_EQ(n, en, "send: frame length on the line");
        for (int i = 0; i < n && i < en; i++)
        {
            CHECK_EQ(out[i], expect[i], "send: byte on the line");
        }
        CHECK_EQ(s_mem[REC_TX_LIST], KEY_SENT | KEY_RSOM | KEY_REOM,
                 "rec:89 MarkBufferSent status word 0x0503");
        run_steps(SEQ_SEND_DONE, NSTEPS(SEQ_SEND_DONE));

        /* The peer's frame arrives on the socket. */
        uint8_t frame[32];
        int fn = build_frame(REC_FRAME[f], 4, frame);
        ModemState *m = modem_of(s_dev);
        m->onReceivedData(s_dev, frame, fn);
        ticks(SETTLE);
        uint32_t entry = REC_RX_LIST + (uint32_t)f * 4;
        CHECK_EQ(s_mem[entry], KEY_FULL_RX | KEY_RSOM | KEY_REOM,
                 "rec:107 MarkBufferReceived key 0x0303");
        CHECK_EQ(s_mem[entry + 1], 4, "rec:108 byte count 4");
        for (int i = 0; i < 4; i++)
        {
            CHECK_EQ(mem_byte(REC_RX_BUF[f], i), REC_FRAME[f][i], "rec:112 received byte");
        }
        run_steps(SEQ_RECEIVE_DONE, NSTEPS(SEQ_RECEIVE_DONE));
    }
    CHECK_EQ(s_mem[REC_RX_LIST + 12], KEY_EMPTY_RX, "rec:256 fourth receive entry still empty");
    end();
}

/* ======================================================================== */
/* Two cards (see the file header)                                         */
/* ======================================================================== */

static void test_two_cards(void)
{
    s_test = "two_cards";
    memset(s_mem, 0, sizeof s_mem);
    Device *a = card_new(1);
    Device *b = card_new(2);
    if (!a || !b)
    {
        printf("  FAIL two_cards: could not create two cards\n");
        s_failed++;
        card_free(a);
        card_free(b);
        return;
    }
    CHECK_EQ(b->startAddress, 01660, "card 2 base address");
    wr_on(a, WTCR, 0001);
    wr_on(b, WTCR, 0040);
    CHECK_EQ(rd_on(a, RTSR), 0001, "card 1 IOX+6 keeps card 1's IOX+7 value");
    CHECK_EQ(rd_on(b, RTSR), 0040, "card 2 IOX+6 keeps card 2's IOX+7 value");
    wr_on(a, WSAR, 0111);
    wr_on(b, WSAR, 0222);
    s_dev = a;
    dma_cmd(DUMP_AREA, CMD_DUMP_DATA);
    CHECK_EQ(s_mem[DUMP_AREA + 1], 0111, "card 1 DUMP shows card 1's sync/address");
    /* Reset of card 2 must not touch card 1. */
    dev_reset(b);
    CHECK_EQ(rd_on(a, RTSR), 0001, "card 1 IOX+6 survives a reset of card 2");
    card_free(a);
    card_free(b);
    s_dev = NULL;
}

int main(int argc, char **argv)
{
    bool two_cards = (argc > 1) && (strcmp(argv[1], "--two-cards") == 0);

    printf("HDLC card IOX-level tests%s\n", two_cards ? " (two cards)" : "");
    if (two_cards)
    {
        test_two_cards();
    }
    else
    {
        test_reset_state();
        test_iox_unused_directions();
        test_iox_pcr_sar_dma_address();
        test_iox4_quirk();
        test_iox7_iox6();
        test_iox5_tbmt();
        test_tbmt_level12();
        test_tx_active();
        test_rts_cts();
        test_dtr_dsr();
        test_maintenance_loopback();
        test_dma_initialize();
        test_dma_dump_data_module();
        test_dma_load_dump_registers();
        test_dma_load_dump_bank_zero();
        test_dma_device_clear();
        test_rx_frame();
        test_rx_bad_fcs();
        test_rx_gate();
        test_rx_status_available();
        test_tx_frame();
        test_tx_largest_frame_stuffed();
        test_tx_two_blocks();
        test_bank_latches();
        test_seq_init();
        test_seq_rx_setup();
        test_device_clear_keeps_carrier();
        test_seq_send_receive();
    }

    printf("\n%d checks, %d failed\n", s_checks, s_failed);
    printf("TB_RESULT: %s\n", s_failed == 0 ? "PASS" : "FAIL");
    return s_failed == 0 ? 0 : 1;
}

/* device.c dev_dma_memory_answers asks this (cpu_mms.c): is there memory at the address? */
bool mms_dma_memory_answers(int physical_address);
bool mms_dma_memory_answers(int physical_address)
{
    return physical_address >= 0 && (uint32_t)physical_address < MEM_WORDS;
}
