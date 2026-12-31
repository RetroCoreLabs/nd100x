/*
 * test_hdlc_loki_interop.c - nd100x's HDLC card and LOKI's HDLC card send frames to each other.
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
 * Two HDLC cards, one TCP connection on the loopback address:
 *
 *   card A = nd100x's own card (src/devices/hdlc/), with its own modem layer
 *            (modem.c) as a TCP CLIENT, exactly as nd100x runs it;
 *   card B = LOKI's card core (NDDeviceCore nd_hdlc.c / nd_hdlc_dma.c /
 *            nd_hdlc_signals.c + its DMA engine), compiled from the folder
 *            given at configure time with -DND100X_NDDEVICECORE_DIR=<path>.
 *
 * LOKI's core has no line code: it hands out a frame as address + control +
 * information WITHOUT the FCS (send_frame callback) and takes one in the same
 * form (nd_hdlc_receive_frame); see its include/nd_hdlc.h, "WHAT IS DIFFERENT
 * FROM nd100x" point 2. So B's side of the socket is an adapter in this file,
 * and it uses nd100x's own frame code (hdlc_frame.c) so the format cannot drift:
 *   - B sends: hdlc_frame_build_frame() = flag 0x7E, the bytes with 0x7E and
 *     0x7D sent as 0x7D, byte XOR 0x20, then the CRC-16-CCITT FCS (start
 *     0xFFFF, complemented, low byte first, also escaped), then flag 0x7E;
 *   - B receives: the bytes go through hdlc_frame_add_byte(), the same frame
 *     machine card A's receiver uses; the frame it collects INCLUDES the two
 *     FCS bytes, so B is given length - 2 and fcs_bad = the residue check failed.
 *
 * Both cards are driven only through IOX, IDENT and their ND memory, in the
 * order SINTRAN K was measured to use (src/devices/hdlc/doc/com5025-removal.md
 * section 1): start-up with DEVICE CLEAR and INITIALIZE (the recorded parameter
 * block), RECEIVER START with a receive ring, then TRANSMITTER START with
 * send lists. Interrupts are answered the way SINTRAN does: IDENT, read the
 * transfer status, write +11 = 001734 again after a receive.
 *
 * Each card has its own ND memory. For every frame the MD5 of the payload as
 * it stands in the sender's memory (read back through the send list) is
 * compared, frame by frame and in order, with the MD5 of the payload as it
 * stands in the receiver's memory (read back through the receive blocks,
 * honouring displacement and byte counts): same length, same MD5, nothing lost,
 * nothing repeated, nothing extra. The block keys written back (002403 sent,
 * 001403 received) and the interrupt levels (12 send, 13 receive) are checked
 * too.
 *
 * ND values are octal, as on the machine. Output ends with "TB_RESULT: PASS"
 * or "TB_RESULT: FAIL"; the exit code is 0 only on PASS.
 */

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "cpu_types.h"
#include "devices_types.h"
#include "devices_protos.h"
#include "hdlc/device_hdlc.h"
#include "hdlc/hdlc_frame.h"
#include "hdlc/modem.h"

#include "nd_hdlc.h"

/* ------------------------------------------------------------------------ */
/* Checks                                                                    */
/* ------------------------------------------------------------------------ */

static int s_checks = 0;
static int s_failed = 0;

/* Print only the first failures in full; count all of them. */
#define MAX_PRINTED_FAILS 40

static void check_eq(uint32_t actual, uint32_t expected, const char *who, const char *what,
                     int line)
{
    s_checks++;
    if (actual != expected)
    {
        s_failed++;
        if (s_failed <= MAX_PRINTED_FAILS)
        {
            printf("  FAIL %s: %s: got %06o expected %06o (line %d)\n", who, what,
                   (unsigned)actual, (unsigned)expected, line);
        }
    }
}

#define CHECK_EQ(who, actual, expected, what)                                                      \
    check_eq((uint32_t)(actual), (uint32_t)(expected), (who), (what), __LINE__)

/* ------------------------------------------------------------------------ */
/* MD5. Written for this test from the algorithm as RFC 1321 describes it    */
/* (the algorithm is public; this code is new). It is checked against the    */
/* RFC's own test vectors in test_md5_vectors() before it is used.           */
/* ------------------------------------------------------------------------ */

typedef struct
{
    uint32_t h[4];
    uint64_t length;
    uint8_t block[64];
    uint32_t used;
} Md5;

static const uint32_t MD5_K[64] = {
    0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu, 0xf57c0fafu, 0x4787c62au, 0xa8304613u,
    0xfd469501u, 0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu, 0x6b901122u, 0xfd987193u,
    0xa679438eu, 0x49b40821u, 0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau, 0xd62f105du,
    0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u, 0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu,
    0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au, 0xfffa3942u, 0x8771f681u, 0x6d9d6122u,
    0xfde5380cu, 0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u, 0x289b7ec6u, 0xeaa127fau,
    0xd4ef3085u, 0x04881d05u, 0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u, 0xf4292244u,
    0x432aff97u, 0xab9423a7u, 0xfc93a039u, 0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
    0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u, 0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu,
    0xeb86d391u};

static const uint8_t MD5_S[64] = {7,  12, 17, 22, 7,  12, 17, 22, 7,  12, 17, 22, 7,  12, 17, 22,
                                  5,  9,  14, 20, 5,  9,  14, 20, 5,  9,  14, 20, 5,  9,  14, 20,
                                  4,  11, 16, 23, 4,  11, 16, 23, 4,  11, 16, 23, 4,  11, 16, 23,
                                  6,  10, 15, 21, 6,  10, 15, 21, 6,  10, 15, 21, 6,  10, 15, 21};

static uint32_t rotl32(uint32_t x, uint32_t n)
{
    return (x << n) | (x >> (32u - n));
}

static void md5_block(Md5 *m, const uint8_t *p)
{
    uint32_t w[16];
    for (int i = 0; i < 16; i++)
    {
        w[i] = (uint32_t)p[i * 4] | ((uint32_t)p[i * 4 + 1] << 8) | ((uint32_t)p[i * 4 + 2] << 16) |
               ((uint32_t)p[i * 4 + 3] << 24);
    }
    uint32_t a = m->h[0];
    uint32_t b = m->h[1];
    uint32_t c = m->h[2];
    uint32_t d = m->h[3];
    for (uint32_t i = 0; i < 64; i++)
    {
        uint32_t f;
        uint32_t g;
        if (i < 16)
        {
            f = (b & c) | (~b & d);
            g = i;
        }
        else if (i < 32)
        {
            f = (d & b) | (~d & c);
            g = (5u * i + 1u) % 16u;
        }
        else if (i < 48)
        {
            f = b ^ c ^ d;
            g = (3u * i + 5u) % 16u;
        }
        else
        {
            f = c ^ (b | ~d);
            g = (7u * i) % 16u;
        }
        uint32_t t = d;
        d = c;
        c = b;
        b = b + rotl32(a + f + MD5_K[i] + w[g], MD5_S[i]);
        a = t;
    }
    m->h[0] += a;
    m->h[1] += b;
    m->h[2] += c;
    m->h[3] += d;
}

static void md5_init(Md5 *m)
{
    m->h[0] = 0x67452301u;
    m->h[1] = 0xefcdab89u;
    m->h[2] = 0x98badcfeu;
    m->h[3] = 0x10325476u;
    m->length = 0;
    m->used = 0;
}

static void md5_update(Md5 *m, const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++)
    {
        m->block[m->used++] = data[i];
        if (m->used == 64)
        {
            md5_block(m, m->block);
            m->used = 0;
        }
    }
    m->length += len;
}

static void md5_final(Md5 *m, uint8_t out[16])
{
    uint64_t bits = m->length * 8u;
    uint8_t pad = 0x80u;
    md5_update(m, &pad, 1);
    uint8_t zero = 0;
    while (m->used != 56)
    {
        md5_update(m, &zero, 1);
    }
    uint8_t lenbytes[8];
    for (int i = 0; i < 8; i++)
    {
        lenbytes[i] = (uint8_t)(bits >> (8 * i));
    }
    md5_update(m, lenbytes, 8);
    for (int i = 0; i < 4; i++)
    {
        out[i * 4 + 0] = (uint8_t)(m->h[i]);
        out[i * 4 + 1] = (uint8_t)(m->h[i] >> 8);
        out[i * 4 + 2] = (uint8_t)(m->h[i] >> 16);
        out[i * 4 + 3] = (uint8_t)(m->h[i] >> 24);
    }
}

static void md5_hex(const uint8_t d[16], char out[33])
{
    static const char HEX[] = "0123456789abcdef";
    for (int i = 0; i < 16; i++)
    {
        out[i * 2] = HEX[d[i] >> 4];
        out[i * 2 + 1] = HEX[d[i] & 15u];
    }
    out[32] = '\0';
}

static void md5_of(const uint8_t *data, size_t len, uint8_t out[16])
{
    Md5 m;
    md5_init(&m);
    md5_update(&m, data, len);
    md5_final(&m, out);
}

/* RFC 1321 appendix A.5 test suite. The expected digests were also measured
 * with the system md5sum before they were written here. */
static void test_md5_vectors(void)
{
    static const char *const IN[7] = {
        "",
        "a",
        "abc",
        "message digest",
        "abcdefghijklmnopqrstuvwxyz",
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789",
        "1234567890123456789012345678901234567890123456789012345678901234567890123456789"
        "0",
    };
    static const char *const OUT[7] = {
        "d41d8cd98f00b204e9800998ecf8427e", "0cc175b9c0f1b6a831c399e269772661",
        "900150983cd24fb0d6963f7d28e17f72", "f96b697d7cb7938d525a2f31aaf161d0",
        "c3fcd3d76192e4007dfb496cca67e13b", "d174ab98d277d9f5a5611c2c9f419d9f",
        "57edf4a22be3c955ac49da2e2107b67a",
    };
    for (int i = 0; i < 7; i++)
    {
        uint8_t d[16];
        char hex[33];
        md5_of((const uint8_t *)IN[i], strlen(IN[i]), d);
        md5_hex(d, hex);
        s_checks++;
        if (strcmp(hex, OUT[i]) != 0)
        {
            s_failed++;
            printf("  FAIL md5: RFC 1321 vector %d gave %s expected %s\n", i, hex, OUT[i]);
        }
    }
}

/* ------------------------------------------------------------------------ */
/* Card A's ND memory (nd100x reads and writes it through these, as the CPU  */
/* side does: dev_dma_read / dev_dma_write end here).                        */
/* ------------------------------------------------------------------------ */

Nd100Cpu g_nd100_cpu;

#define MEM_WORDS (1u << 20) /* 20-bit physical address: bank (4 bits) + 16 */
static uint16_t s_mem_a[MEM_WORDS];
static uint16_t s_mem_b[MEM_WORDS];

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
    return s_mem_a[physical_address];
}

void mms_write_physical_memory(int physical_address, uint16_t value, bool privileged)
{
    (void)privileged;
    if (physical_address >= 0 && (uint32_t)physical_address < MEM_WORDS)
    {
        s_mem_a[physical_address] = value;
    }
}

void mms_dma_write_physical_memory(int physical_address, uint16_t value)
{
    mms_write_physical_memory(physical_address, value, false);
}

/* ------------------------------------------------------------------------ */
/* Card B's bus: its own memory behind a one-word-at-a-time DMA master, the  */
/* same shape as NDDeviceCore's own test (test/test_hdlc.c). Each word takes */
/* one tick of the bus.                                                      */
/* ------------------------------------------------------------------------ */

typedef struct
{
    bool pending;
    uint32_t addr;
    bool is_write;
    uint16_t wdata;
} LokiBus;

static bool lb_dma_start(void *ctx, uint32_t address, bool is_write, uint16_t wdata)
{
    LokiBus *b = (LokiBus *)ctx;
    if (b->pending)
    {
        return false;
    }
    b->pending = true;
    b->addr = address;
    b->is_write = is_write;
    b->wdata = wdata;
    return true;
}

static bool lb_dma_poll(void *ctx, uint16_t *out_rdata, bool *out_err)
{
    LokiBus *b = (LokiBus *)ctx;
    if (!b->pending)
    {
        return false;
    }
    b->pending = false;
    if (out_err)
    {
        *out_err = false;
    }
    if (b->addr >= MEM_WORDS)
    {
        /* Nothing answers outside the memory: a bus error, not a made-up value. */
        if (out_err)
        {
            *out_err = true;
        }
        return true;
    }
    if (b->is_write)
    {
        s_mem_b[b->addr] = b->wdata;
    }
    else if (out_rdata)
    {
        *out_rdata = s_mem_b[b->addr];
    }
    return true;
}

static bool lb_dma_busy(void *ctx)
{
    return ((LokiBus *)ctx)->pending;
}

static const nd_bus_hal LOKI_HAL = {
    .irq_set = NULL, /* interrupt_bits is read after every tick instead */
    .dma_start = lb_dma_start,
    .dma_poll = lb_dma_poll,
    .dma_busy = lb_dma_busy,
    .ticks = NULL,
    .trace = NULL,
};

/* ------------------------------------------------------------------------ */
/* Register offsets and bits (octal)                                         */
/* ------------------------------------------------------------------------ */

#define RRTS 010 /* read receiver transfer status      */
#define WRTC 011 /* write receiver transfer control    */
#define RTTS 012 /* read transmitter transfer status   */
#define WTTC 013 /* write transmitter transfer control */
#define WSAR 003 /* write sync/address                 */
#define WTCR 007 /* write transmitter control          */
#define WDMA 015 /* write DMA address                  */
#define RDCR 016 /* read DMA command                   */
#define WDCR 017 /* write DMA command                  */

#define RS_FRAME_END  0001000
#define RS_LIST_EMPTY 0004000
#define RS_OVERRUN    0100000
#define TS_FINISHED   0004000

#define KEY_MASK     0003400
#define KEY_EMPTY_RX 0001000
#define KEY_FULL_RX  0001400
#define KEY_TO_SEND  0002000
#define KEY_SENT     0002400
#define KEY_NEW_LIST 0003000
#define KEY_RSOM     0000001
#define KEY_REOM     0000002

#define BANK(b) ((uint32_t)(b) << 16)

/* The recorded parameter block (spec section 1 step 11): mode, sync and
 * length 0, displacements 0, maximum receive block 001160 bytes. */
#define REC_PARAM       0121376u
#define REC_MAX_RX_BLK  01160u
#define REC_DISPL1      0u
#define REC_DISPL2      0u
#define RX_LIST         0121416u /* recorded receive list address, bank 0 */
#define RX_RING         48u      /* empty blocks in the ring, then a new-list pointer */
#define RX_BUF_BASE     BANK(5)  /* the recording's receive blocks were in bank 5 */
#define RX_BUF_WORDS    ((REC_MAX_RX_BLK + 1u) / 2u)
#define TX_LIST         0152221u /* recorded send list address, bank 4 */
#define TX_BANK         4u
#define TX_DATA         (BANK(TX_BANK) + 0160000u)
#define TX_BLOCK_SPLIT  201u     /* odd on purpose: a multi-block frame's blocks hold 201 bytes */

/* The largest frame both cards take: nd100x's receive frame buffer is
 * HDLC_MAX_FRAME_SIZE bytes INCLUDING the 2 FCS bytes (hdlc_frame.c), and
 * LOKI's ND_HDLC_MAX_RX_FRAME is 1022 for the same reason (nd_hdlc.h). */
#define MAX_FRAME (HDLC_MAX_FRAME_SIZE - 2)

#define FRAMES_PER_DIR 200
#define BATCH_MAX      8

/* ------------------------------------------------------------------------ */
/* One card, seen the way SINTRAN's driver sees it                           */
/* ------------------------------------------------------------------------ */

typedef struct
{
    uint16_t len;
    uint8_t md5[16];
} FrameRecord;

typedef struct Card Card;
struct Card
{
    const char *name;
    uint16_t *mem;
    uint16_t ident_code;
    uint16_t (*rd)(Card *c, uint32_t reg);
    void (*wr)(Card *c, uint32_t reg, uint16_t v);
    uint16_t (*ident)(Card *c, uint16_t level);
    uint16_t (*bits)(Card *c);
    void (*tick)(Card *c);

    Device *dev;  /* card A */
    nd_hdlc *loki; /* card B */
    nd_dma_engine *eng;

    /* What this card sends: the generated frames and the send log in order. */
    uint32_t rng;
    int sent_count;            /* frames put in send lists                   */
    FrameRecord sent[FRAMES_PER_DIR];
    bool tx_busy;              /* a TRANSMITTER START list is not finished    */
    int tx_list_frames;        /* frames in the running list                  */
    int tx_list_first;         /* index of its first frame                    */
    int tx_list_entries;       /* entries in the running list                 */
    uint16_t tx_entry_low[BATCH_MAX * 8]; /* RSOM/REOM bits of each entry     */
    int tx_starts;
    int level12_events;
    int level12_finished;
    uint16_t level12_mid_value; /* RTTS seen on a level 12 before the list ended */
    int level12_mid_count;
    int ticks_dma_command_busy; /* most ticks IOX+16 stayed non-zero after a command */

    /* What this card receives. */
    uint32_t rx_cursor;        /* next ring entry to look at                  */
    int recv_count;
    int level13_events;
    int level13_frame_end;
    int rx_frames_seen_by_irq; /* frames found by the level-13 handler        */
    int level13_other;         /* level 13 without frame end                  */
    uint16_t level13_other_rrts[8]; /* the first values +10 read then        */
    const char *busy_cmd;      /* the command that kept +16 busy longest       */
    Md5 combined_rx;
};

/* --- card A: nd100x ------------------------------------------------------ */

static uint16_t a_rd(Card *c, uint32_t reg)
{
    return c->dev->Read(c->dev, c->dev->startAddress + reg);
}
static void a_wr(Card *c, uint32_t reg, uint16_t v)
{
    c->dev->Write(c->dev, c->dev->startAddress + reg, v);
}
static uint16_t a_ident(Card *c, uint16_t level)
{
    return c->dev->Ident(c->dev, level);
}
static uint16_t a_bits(Card *c)
{
    return (uint16_t)c->dev->interruptBits;
}
static void a_tick(Card *c)
{
    (void)c->dev->Tick(c->dev);
}

/* --- card B: LOKI -------------------------------------------------------- */

static uint16_t b_rd(Card *c, uint32_t reg)
{
    nd_device *d = nd_hdlc_device(c->loki);
    return d->vt->read(d, d->start_address + reg);
}
static void b_wr(Card *c, uint32_t reg, uint16_t v)
{
    nd_device *d = nd_hdlc_device(c->loki);
    d->vt->write(d, d->start_address + reg, v);
}
static uint16_t b_ident(Card *c, uint16_t level)
{
    nd_device *d = nd_hdlc_device(c->loki);
    return d->vt->ident(d, level);
}
static uint16_t b_bits(Card *c)
{
    return nd_hdlc_device(c->loki)->interrupt_bits;
}
static void b_tick(Card *c)
{
    nd_device *d = nd_hdlc_device(c->loki);
    nd_dma_engine_tick(c->eng);
    (void)d->vt->tick(d);
}

/* --- memory helpers (high byte of a word first) ------------------------- */

static uint8_t mem_byte(const uint16_t *mem, uint32_t word_addr, uint32_t i)
{
    uint16_t w = mem[(word_addr + i / 2u) & (MEM_WORDS - 1u)];
    return (i % 2u) == 0 ? (uint8_t)(w >> 8) : (uint8_t)(w & 0xFFu);
}

static void put_bytes(uint16_t *mem, uint32_t word_addr, const uint8_t *data, uint32_t len)
{
    for (uint32_t i = 0; i < len; i++)
    {
        uint32_t a = (word_addr + i / 2u) & (MEM_WORDS - 1u);
        if ((i % 2u) == 0)
        {
            mem[a] = (uint16_t)((mem[a] & 0x00FFu) | ((uint16_t)data[i] << 8));
        }
        else
        {
            mem[a] = (uint16_t)((mem[a] & 0xFF00u) | data[i]);
        }
    }
}

static void put_entry(uint16_t *mem, uint32_t at, uint16_t key, uint16_t count, uint32_t addr)
{
    mem[at + 0] = key;
    mem[at + 1] = count;
    mem[at + 2] = (uint16_t)((addr >> 16) & 0xFFu);
    mem[at + 3] = (uint16_t)(addr & 0xFFFFu);
}

static uint32_t entry_addr(const uint16_t *mem, uint32_t at)
{
    return ((uint32_t)(mem[at + 2] & 0xFFu) << 16) | mem[at + 3];
}

/* ------------------------------------------------------------------------ */
/* The frames: sizes and payloads from a fixed-seed generator               */
/* ------------------------------------------------------------------------ */

static uint32_t xorshift32(uint32_t *s)
{
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

/* Sizes that matter, then random ones: 1 byte, odd lengths, the receive
 * block edge (001160 = 624 bytes), multi-block frames, the largest frame. */
static const uint16_t SPECIAL_SIZES[] = {1,   2,   3,   5,   7,   200, 201, 202, 402, 403,
                                         623, 624, 625, 626, 1021, MAX_FRAME, MAX_FRAME, 1};

static uint16_t frame_size(Card *c, int index)
{
    int n = (int)(sizeof(SPECIAL_SIZES) / sizeof(SPECIAL_SIZES[0]));
    if (index < n)
    {
        return SPECIAL_SIZES[index];
    }
    if (index % 25 == 0)
    {
        return MAX_FRAME;
    }
    return (uint16_t)(1u + xorshift32(&c->rng) % MAX_FRAME);
}

/* ------------------------------------------------------------------------ */
/* IOX sequences (spec section 1)                                           */
/* ------------------------------------------------------------------------ */

/* After a DMA command write SINTRAN reads +16. nd100x runs a command inside
 * the IOX write; LOKI runs it as bus cycles over later ticks (nd_hdlc.h point
 * 1), so here the card is ticked until +16 reads 0 and the most ticks it took
 * is reported. */
static void wait_dma_command_done(Card *c, const char *what)
{
    int n = 0;
    while (c->rd(c, RDCR) != 0 && n < 100000)
    {
        c->tick(c);
        n++;
    }
    CHECK_EQ(c->name, c->rd(c, RDCR), 0, what);
    if (n > c->ticks_dma_command_busy)
    {
        c->ticks_dma_command_busy = n;
        c->busy_cmd = what;
    }
}

static void level_is(Card *c, int lvl, uint32_t expect, const char *what)
{
    CHECK_EQ(c->name, (c->bits(c) >> lvl) & 1u, expect, what);
}

static void sintran_start_up(Card *c)
{
    uint16_t *m = c->mem;
    m[REC_PARAM + 0] = 0;
    m[REC_PARAM + 1] = 0;
    m[REC_PARAM + 2] = 0;
    m[REC_PARAM + 3] = REC_DISPL1;
    m[REC_PARAM + 4] = REC_DISPL2;
    m[REC_PARAM + 5] = REC_MAX_RX_BLK;
    m[REC_PARAM + 6] = 0;

    CHECK_EQ(c->name, c->rd(c, RRTS), 0000140, "start-up: +10 = 000140 (SD, DSR)");
    c->wr(c, WSAR, 000020);
    c->wr(c, WTCR, 000020);
    c->wr(c, WTTC, 000020);
    c->wr(c, WDCR, 000020); /* DEVICE CLEAR */
    wait_dma_command_done(c, "start-up: +16 after DEVICE CLEAR");
    c->wr(c, WTCR, 000002);
    c->wr(c, WRTC, 000100);
    c->wr(c, WRTC, 000140);
    c->wr(c, WDCR, 000140); /* DEVICE CLEAR */
    wait_dma_command_done(c, "start-up: +16 after second DEVICE CLEAR");
    c->wr(c, WRTC, 000100);
    c->wr(c, WDMA, (uint16_t)REC_PARAM);
    c->wr(c, WDCR, 000400); /* INITIALIZE */
    wait_dma_command_done(c, "start-up: +16 after INITIALIZE");
    CHECK_EQ(c->name, m[REC_PARAM + 6], 0102164, "INITIALIZE wrote back the checksum 0102164");
    level_is(c, 12, 0, "start-up: no level 12");
    level_is(c, 13, 0, "start-up: no level 13");
}

static void sintran_receiver_setup(Card *c)
{
    uint16_t *m = c->mem;
    for (uint32_t i = 0; i < RX_RING; i++)
    {
        put_entry(m, RX_LIST + i * 4u, KEY_EMPTY_RX, 0, RX_BUF_BASE + i * RX_BUF_WORDS);
    }
    put_entry(m, RX_LIST + RX_RING * 4u, KEY_NEW_LIST, 0, RX_LIST);

    c->wr(c, WRTC, 000100);
    c->wr(c, WDMA, (uint16_t)RX_LIST);
    c->wr(c, WDCR, 001000); /* RECEIVER START, bank 0 */
    wait_dma_command_done(c, "rx setup: +16 after RECEIVER START");
    level_is(c, 13, 0, "rx setup: no level 13 before the 001734 write");
    c->wr(c, WRTC, 001734);
    level_is(c, 13, 1, "rx setup: level 13 (modem status change)");
    CHECK_EQ(c->name, c->ident(c, 13), c->ident_code, "rx setup: IDENT level 13");
    CHECK_EQ(c->name, c->rd(c, RRTS), 0000144,
             "rx setup: +10 = 000144 (receiver active, SD, DSR; 000104 before BUGS.md H6)");
    c->wr(c, WRTC, 001734);
    level_is(c, 13, 0, "rx setup: no level 13 after the second 001734");
    c->rx_cursor = 0;
}

/* Put the next batch of frames in a send list and start the transmitter. */
static void sintran_send_batch(Card *c, int frames)
{
    uint16_t *m = c->mem;
    uint32_t data = TX_DATA;
    int e = 0;
    c->tx_list_first = c->sent_count;
    for (int f = 0; f < frames; f++)
    {
        int index = c->sent_count;
        uint16_t len = frame_size(c, index);
        uint8_t payload[MAX_FRAME];
        for (uint32_t i = 0; i < len; i++)
        {
            payload[i] = (uint8_t)xorshift32(&c->rng);
        }
        /* Odd-numbered frames go in blocks of TX_BLOCK_SPLIT bytes. */
        uint32_t split = (index % 2 == 1) ? TX_BLOCK_SPLIT : MAX_FRAME;
        Md5 md;
        md5_init(&md);
        for (uint32_t off = 0; off < len; off += split)
        {
            uint32_t n = (len - off < split) ? (len - off) : split;
            uint16_t low = 0;
            if (off == 0)
            {
                low |= KEY_RSOM;
            }
            if (off + n == len)
            {
                low |= KEY_REOM;
            }
            put_bytes(m, data, payload + off, n);
            put_entry(m, BANK(TX_BANK) + TX_LIST + (uint32_t)e * 4u,
                      (uint16_t)(KEY_TO_SEND | low), (uint16_t)n, data);
            /* The MD5 is taken from what now stands in ND memory. */
            for (uint32_t i = 0; i < n; i++)
            {
                uint8_t b = mem_byte(m, data, i);
                md5_update(&md, &b, 1);
            }
            c->tx_entry_low[e] = low;
            e++;
            data += (n + 1u) / 2u;
        }
        c->sent[index].len = len;
        md5_final(&md, c->sent[index].md5);
        c->sent_count++;
    }
    m[BANK(TX_BANK) + TX_LIST + (uint32_t)e * 4u] = 0; /* end of list */
    c->tx_list_entries = e;
    c->tx_list_frames = frames;

    c->wr(c, WRTC, 001734);
    c->wr(c, WDMA, (uint16_t)TX_LIST);
    c->wr(c, WDCR, (uint16_t)(002000 | TX_BANK)); /* TRANSMITTER START, bank 4 */
    wait_dma_command_done(c, "send: +16 after TRANSMITTER START");
    c->wr(c, WTTC, 001134);
    c->tx_busy = true;
    c->tx_starts++;
}

/* Level 12: IDENT, read +12. At the end of the list it must read 007505 and
 * every entry must carry key 002400 with its own RSOM/REOM bits kept. */
static void on_level12(Card *c)
{
    CHECK_EQ(c->name, c->ident(c, 12), c->ident_code, "level 12: IDENT");
    uint16_t rtts = c->rd(c, RTTS);
    c->level12_events++;
    if (!(rtts & TS_FINISHED))
    {
        c->level12_mid_value = rtts;
        c->level12_mid_count++;
        return;
    }
    c->level12_finished++;
    CHECK_EQ(c->name, rtts, 0007505, "level 12 at list end: +12 = 007505");
    for (int e = 0; e < c->tx_list_entries; e++)
    {
        CHECK_EQ(c->name, c->mem[BANK(TX_BANK) + TX_LIST + (uint32_t)e * 4u],
                 KEY_SENT | c->tx_entry_low[e], "send list key written back (002403 for one block)");
    }
    c->tx_busy = false;
}

/* Take every complete frame now in the receive ring, check it against the
 * peer's send log, and give its blocks back to the card as empty. */
static void harvest(Card *c, Card *peer)
{
    uint16_t *m = c->mem;
    for (;;)
    {
        /* Find the end of the next frame: consecutive full blocks up to REOM. */
        uint32_t idx = c->rx_cursor;
        uint32_t nblocks = 0;
        bool complete = false;
        while (nblocks < RX_RING)
        {
            uint16_t key = m[RX_LIST + idx * 4u];
            if ((key & KEY_MASK) != KEY_FULL_RX)
            {
                break;
            }
            nblocks++;
            if (key & KEY_REOM)
            {
                complete = true;
                break;
            }
            idx = (idx + 1u) % RX_RING;
        }
        if (!complete)
        {
            return;
        }

        Md5 md;
        md5_init(&md);
        uint32_t total = 0;
        idx = c->rx_cursor;
        for (uint32_t k = 0; k < nblocks; k++)
        {
            uint32_t at = RX_LIST + idx * 4u;
            uint16_t key = m[at];
            uint16_t expect_key = (uint16_t)(KEY_FULL_RX | ((k + 1u == nblocks) ? 3u : 1u));
            CHECK_EQ(c->name, key, expect_key,
                     "receive key written back (001403 last block, 001401 before it)");
            uint32_t displ = (k == 0) ? REC_DISPL1 : REC_DISPL2;
            uint32_t count = m[at + 1];
            uint32_t buf = entry_addr(m, at);
            for (uint32_t i = 0; i < count; i++)
            {
                uint8_t b = mem_byte(m, buf, displ + i);
                md5_update(&md, &b, 1);
            }
            total += count;
            /* SINTRAN gives the block back. */
            put_entry(m, at, KEY_EMPTY_RX, 0, RX_BUF_BASE + idx * RX_BUF_WORDS);
            idx = (idx + 1u) % RX_RING;
        }
        c->rx_cursor = idx;
        uint8_t digest[16];
        md5_final(&md, digest);
        md5_update(&c->combined_rx, digest, 16);

        int k = c->recv_count;
        c->recv_count++;
        if (k >= peer->sent_count)
        {
            CHECK_EQ(c->name, (uint32_t)k, (uint32_t)peer->sent_count,
                     "a frame arrived that the peer never sent (extra or repeated)");
            continue;
        }
        CHECK_EQ(c->name, total, peer->sent[k].len, "frame length, sender vs receiver");
        s_checks++;
        if (memcmp(digest, peer->sent[k].md5, 16) != 0)
        {
            s_failed++;
            if (s_failed <= MAX_PRINTED_FAILS)
            {
                char hs[33];
                char hr[33];
                md5_hex(peer->sent[k].md5, hs);
                md5_hex(digest, hr);
                printf("  FAIL %s: frame %d (%u bytes): MD5 sent %s received %s\n", c->name, k,
                       (unsigned)peer->sent[k].len, hs, hr);
            }
        }
    }
}

/* Level 13: IDENT, read +10, take the frames, write +11 = 001734 again. */
static void on_level13(Card *c, Card *peer)
{
    CHECK_EQ(c->name, c->ident(c, 13), c->ident_code, "level 13: IDENT");
    uint16_t rrts = c->rd(c, RRTS);
    c->level13_events++;
    if (rrts & (RS_LIST_EMPTY | RS_OVERRUN))
    {
        CHECK_EQ(c->name, rrts & (RS_LIST_EMPTY | RS_OVERRUN), 0,
                 "level 13: receive list empty / overrun (frames would be lost)");
    }
    if (rrts & RS_FRAME_END)
    {
        c->level13_frame_end++;
        CHECK_EQ(c->name, rrts, 0001555,
                 "level 13 after a frame: +10 = 001555 (001515 before BUGS.md H6)");
        int before = c->recv_count;
        harvest(c, peer);
        c->rx_frames_seen_by_irq += c->recv_count - before;
    }
    else
    {
        /* 001734 enables the block end interrupt too. A card that writes a
         * frame over several ticks (LOKI) can raise level 13 at the end of a
         * frame's first block, before the frame ends; that is the only other
         * level 13 allowed: block end, no frame end. */
        CHECK_EQ(c->name, rrts, 0000555,
                 "level 13 without frame end: only a block end inside a frame (+10 = 000555; "
                 "000515 before BUGS.md H6)");
        if (c->level13_other < 8)
        {
            c->level13_other_rrts[c->level13_other] = rrts;
        }
        c->level13_other++;
    }
    c->wr(c, WRTC, 001734);
}

static void service(Card *c, Card *peer)
{
    uint16_t bits = c->bits(c);
    if (bits & (1u << 13))
    {
        on_level13(c, peer);
    }
    if (bits & (1u << 12))
    {
        on_level12(c);
    }
}

/* ------------------------------------------------------------------------ */
/* Card B's line adapter: nd100x's on-wire format over the TCP socket        */
/* ------------------------------------------------------------------------ */

#define ADAPTER_QUEUE 64

typedef struct
{
    int fd;
    HDLCFrame decoder;            /* nd100x's frame machine (hdlc_frame.c)   */
    uint8_t q[ADAPTER_QUEUE][HDLC_MAX_FRAME_SIZE];
    uint16_t qlen[ADAPTER_QUEUE];
    bool qbad[ADAPTER_QUEUE];
    int qhead;
    int qcount;
    int frames_out;
    int frames_in;
    int fcs_errors;
    int write_errors;
} Adapter;

static Adapter s_adapter;

static bool write_all(int fd, const uint8_t *p, int n)
{
    while (n > 0)
    {
        ssize_t w = send(fd, p, (size_t)n, MSG_NOSIGNAL);
        if (w < 0 && (errno == EINTR || errno == EAGAIN))
        {
            continue;
        }
        if (w <= 0)
        {
            return false;
        }
        p += w;
        n -= (int)w;
    }
    return true;
}

/* LOKI's send_frame: the frame comes WITHOUT the FCS (nd_hdlc.h). Build the
 * line bytes with nd100x's encoder, which adds the FCS, and write them. */
static bool adapter_send_frame(void *ctx, const uint8_t *frame, uint16_t len)
{
    Adapter *ad = (Adapter *)ctx;
    uint8_t line[2 * (ND_HDLC_OUTBOUND_BYTES + 2) + 2];
    int n = hdlc_frame_build_frame(frame, len, line, (int)sizeof(line));
    if (n <= 0)
    {
        ad->write_errors++;
        return true; /* counted; the check on write_errors fails the run */
    }
    if (!write_all(ad->fd, line, n))
    {
        ad->write_errors++;
    }
    ad->frames_out++;
    return true;
}

/* Read what the socket has, decode it into frames, queue them. */
static void adapter_poll_socket(Adapter *ad)
{
    uint8_t buf[8192];
    for (;;)
    {
        ssize_t n = recv(ad->fd, buf, sizeof buf, MSG_DONTWAIT);
        if (n <= 0)
        {
            return;
        }
        for (ssize_t i = 0; i < n; i++)
        {
            if (!hdlc_frame_add_byte(&ad->decoder, buf[i]))
            {
                continue;
            }
            /* The frame machine's buffer holds the frame WITH its 2 FCS bytes. */
            int len = hdlc_frame_get_frame_length(&ad->decoder) - 2;
            bool bad = !hdlc_frame_is_crc_valid(&ad->decoder);
            if (bad)
            {
                ad->fcs_errors++;
            }
            if (ad->qcount == ADAPTER_QUEUE || len < 0)
            {
                ad->write_errors++;
                continue;
            }
            int slot = (ad->qhead + ad->qcount) % ADAPTER_QUEUE;
            memcpy(ad->q[slot], hdlc_frame_get_frame_data(&ad->decoder), (size_t)len);
            ad->qlen[slot] = (uint16_t)len;
            ad->qbad[slot] = bad;
            ad->qcount++;
            ad->frames_in++;
        }
    }
}

/* Offer queued frames to card B; a refusal keeps the frame for a later tick. */
static void adapter_feed(Adapter *ad, nd_hdlc *h)
{
    while (ad->qcount > 0)
    {
        int slot = ad->qhead;
        if (!nd_hdlc_receive_frame(h, ad->q[slot], ad->qlen[slot], ad->qbad[slot]))
        {
            return;
        }
        ad->qhead = (ad->qhead + 1) % ADAPTER_QUEUE;
        ad->qcount--;
    }
}

/* ------------------------------------------------------------------------ */
/* The run                                                                   */
/* ------------------------------------------------------------------------ */

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void tick_both(Card *a, Card *b)
{
    a->tick(a);
    service(a, b);
    adapter_poll_socket(&s_adapter);
    adapter_feed(&s_adapter, b->loki);
    b->tick(b);
    service(b, a);
}

/* One frame per send list, as SINTRAN K was recorded sending (spec section 1,
 * rec:66-74: one entry, then key 0). Both directions run at once, so the
 * frames of the two directions interleave on the wire.
 * First half: the next frame goes out only when the peer has taken the last
 * one (stop and wait). Second half: back to back - the next list starts as
 * soon as the last one finished, up to BATCH_MAX frames not yet taken by the
 * peer, as a link protocol's window would allow; BATCH_MAX frames of at most
 * 2 receive blocks each fit the receive ring (RX_RING blocks). */
static void maybe_send(Card *c, Card *peer)
{
    if (c->tx_busy || c->sent_count >= FRAMES_PER_DIR)
    {
        return;
    }
    int window = (c->sent_count < FRAMES_PER_DIR / 2) ? 1 : BATCH_MAX;
    if (c->sent_count - peer->recv_count >= window)
    {
        return;
    }
    sintran_send_batch(c, 1);
}

static void summary(Card *tx, Card *rx)
{
    Md5 m;
    md5_init(&m);
    for (int i = 0; i < tx->sent_count; i++)
    {
        md5_update(&m, tx->sent[i].md5, 16);
    }
    uint8_t ds[16];
    uint8_t dr[16];
    md5_final(&m, ds);
    Md5 r = rx->combined_rx;
    md5_final(&r, dr);
    char hs[33];
    char hr[33];
    md5_hex(ds, hs);
    md5_hex(dr, hr);
    printf("%s -> %s: sent %d frames, received %d, combined MD5 sent %s received %s %s\n",
           tx->name, rx->name, tx->sent_count, rx->recv_count, hs, hr,
           strcmp(hs, hr) == 0 ? "(same)" : "(DIFFERENT)");
    s_checks++;
    if (strcmp(hs, hr) != 0)
    {
        s_failed++;
    }
}

int main(void)
{
    printf("HDLC interop: nd100x card <-> LOKI card over TCP\n");
    test_md5_vectors();

    /* --- B's end of the socket: listen on a port the system picks -------- */
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    socklen_t salen = sizeof sa;
    if (lfd < 0 || bind(lfd, (struct sockaddr *)&sa, sizeof sa) != 0 || listen(lfd, 1) != 0 ||
        getsockname(lfd, (struct sockaddr *)&sa, &salen) != 0)
    {
        printf("  FAIL: could not listen on the loopback address (errno %d)\n", errno);
        printf("TB_RESULT: FAIL\n");
        return 1;
    }
    int port = ntohs(sa.sin_port);

    /* --- card A: nd100x, made as devicemanager.c makes it --------------- */
    static Card a;
    static Card b;
    memset(s_mem_a, 0, sizeof s_mem_a);
    memset(s_mem_b, 0, sizeof s_mem_b);
    a.name = "A(nd100x)";
    a.mem = s_mem_a;
    a.rd = a_rd;
    a.wr = a_wr;
    a.ident = a_ident;
    a.bits = a_bits;
    a.tick = a_tick;
    a.rng = 0x1234567u;
    a.dev = hdlc_create_device(1);
    if (!a.dev)
    {
        printf("  FAIL: hdlc_create_device(1) returned NULL\nTB_RESULT: FAIL\n");
        close(lfd);
        return 1;
    }
    dev_reset(a.dev);
    a.ident_code = a.dev->identCode;
    ModemState *modem = ((HDLCData *)a.dev->deviceData)->modem;
    modem_start(modem, false, "127.0.0.1", port);

    struct pollfd pfd = {.fd = lfd, .events = POLLIN, .revents = 0};
    int pr = poll(&pfd, 1, 10000);
    s_adapter.fd = (pr == 1) ? accept(lfd, NULL, NULL) : -1;
    close(lfd);
    double t0 = now_s();
    while (!atomic_load(&modem->connected) && now_s() - t0 < 10.0)
    {
        usleep(1000);
    }
    if (s_adapter.fd < 0 || !atomic_load(&modem->connected))
    {
        printf("  FAIL: card A's modem did not connect to port %d\nTB_RESULT: FAIL\n", port);
        if (s_adapter.fd >= 0)
        {
            close(s_adapter.fd);
        }
        dev_destroy(a.dev);
        free(a.dev);
        return 1;
    }
    int one = 1;
    setsockopt(s_adapter.fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    hdlc_frame_init(&s_adapter.decoder);
    printf("TCP link up on 127.0.0.1:%d (card A = nd100x modem client, card B = adapter)\n", port);

    /* --- card B: LOKI ---------------------------------------------------- */
    static LokiBus bus;
    static nd_dma_engine eng;
    static nd_hdlc loki;
    memset(&bus, 0, sizeof bus);
    nd_dma_engine_init(&eng, &LOKI_HAL, &bus);
    if (!nd_hdlc_init(&loki, 1, &LOKI_HAL, &bus, &eng, adapter_send_frame, &s_adapter))
    {
        printf("  FAIL: nd_hdlc_init failed\nTB_RESULT: FAIL\n");
        return 1;
    }
    nd_hdlc_set_carrier(&loki, true);
    b.name = "B(LOKI)";
    b.mem = s_mem_b;
    b.rd = b_rd;
    b.wr = b_wr;
    b.ident = b_ident;
    b.bits = b_bits;
    b.tick = b_tick;
    b.loki = &loki;
    b.eng = &eng;
    b.ident_code = nd_hdlc_device(&loki)->ident_code;
    b.rng = 0x89abcdeu;
    CHECK_EQ("A/B", a.ident_code, 0150, "thumbwheel 1 ident code");
    CHECK_EQ("A/B", b.ident_code, 0150, "thumbwheel 1 ident code");
    /* The interrupt that the carrier change raised on B is the one SINTRAN
     * never sees: the carrier is up before its first read (rec:2). nd100x's
     * modem raises its signals without one (the start-up check says so). */
    if (b.bits(&b) & (1u << 13))
    {
        (void)b.ident(&b, 13);
    }

    md5_init(&a.combined_rx);
    md5_init(&b.combined_rx);

    sintran_start_up(&a);
    sintran_start_up(&b);
    sintran_receiver_setup(&a);
    sintran_receiver_setup(&b);

    /* --- traffic --------------------------------------------------------- */
    double start = now_s();
    long ticks = 0;
    while (now_s() - start < 120.0)
    {
        maybe_send(&a, &b);
        maybe_send(&b, &a);
        tick_both(&a, &b);
        ticks++;
        if (a.recv_count >= FRAMES_PER_DIR && b.recv_count >= FRAMES_PER_DIR && !a.tx_busy &&
            !b.tx_busy)
        {
            break;
        }
        if (a.recv_count > FRAMES_PER_DIR || b.recv_count > FRAMES_PER_DIR)
        {
            break;
        }
    }
    /* A quiet time: anything that arrives now is extra. */
    double quiet = now_s();
    while (now_s() - quiet < 0.3)
    {
        tick_both(&a, &b);
        ticks++;
    }
    double secs = now_s() - start;

    CHECK_EQ("A", a.sent_count, FRAMES_PER_DIR, "frames A put in send lists");
    CHECK_EQ("B", b.sent_count, FRAMES_PER_DIR, "frames B put in send lists");
    CHECK_EQ("B", b.recv_count, a.sent_count, "frames B received = frames A sent");
    CHECK_EQ("A", a.recv_count, b.sent_count, "frames A received = frames B sent");
    CHECK_EQ("A", a.tx_busy, 0, "A's last send list finished");
    CHECK_EQ("B", b.tx_busy, 0, "B's last send list finished");
    /* Every receive raised its own level 13 with frame end, one frame each. */
    CHECK_EQ("A", a.level13_frame_end, a.recv_count, "one level 13 per received frame");
    CHECK_EQ("B", b.level13_frame_end, b.recv_count, "one level 13 per received frame");
    CHECK_EQ("A", a.rx_frames_seen_by_irq, a.recv_count, "every frame found by a level 13");
    CHECK_EQ("B", b.rx_frames_seen_by_irq, b.recv_count, "every frame found by a level 13");
    /* Every send (one frame per list) raised exactly one level 12, which read 007505. */
    CHECK_EQ("A", a.tx_starts, a.sent_count, "one send list per frame");
    CHECK_EQ("B", b.tx_starts, b.sent_count, "one send list per frame");
    CHECK_EQ("A", a.level12_finished, a.tx_starts, "one finishing level 12 per send list");
    CHECK_EQ("B", b.level12_finished, b.tx_starts, "one finishing level 12 per send list");
    CHECK_EQ("A", a.level12_events, a.tx_starts, "no other level 12");
    CHECK_EQ("B", b.level12_events, b.tx_starts, "no other level 12");
    /* Line counters on both sides. */
    HDLCData *ad = (HDLCData *)a.dev->deviceData;
    CHECK_EQ("A", ad->framesTx, (uint32_t)a.sent_count, "nd100x framesTx");
    CHECK_EQ("A", ad->framesRx, (uint32_t)a.recv_count, "nd100x framesRx");
    CHECK_EQ("A", ad->framesRxErrors, 0, "nd100x frames with a bad FCS");
    CHECK_EQ("A", modem->txDropped + modem->rxDropped, 0, "nd100x modem bytes dropped");
    CHECK_EQ("B", loki.frames_tx, (uint32_t)b.sent_count, "LOKI frames_tx");
    CHECK_EQ("B", loki.frames_rx, (uint32_t)b.recv_count, "LOKI frames_rx");
    CHECK_EQ("B", loki.frames_rx_errors, 0, "LOKI frames with a bad FCS");
    CHECK_EQ("B", loki.rx_frames_too_long + loki.tx_frames_no_carrier + loki.bus_errors, 0,
             "LOKI frames lost (too long / no carrier / bus error)");
    CHECK_EQ("B", s_adapter.frames_out, b.sent_count, "adapter: frames B put on the line");
    CHECK_EQ("B", s_adapter.frames_in, a.sent_count, "adapter: frames decoded from the line");
    CHECK_EQ("B", s_adapter.fcs_errors, 0, "adapter: frames with a bad FCS");
    CHECK_EQ("B", s_adapter.write_errors, 0, "adapter: line errors");

    summary(&a, &b);
    summary(&b, &a);
    printf("ticks %ld, %.2f s; level 12: A %d (%d mid-list) B %d (%d mid-list, last +12 %06o); "
           "level 13: A %d B %d\n",
           ticks, secs, a.level12_events, a.level12_mid_count, b.level12_events,
           b.level12_mid_count, (unsigned)b.level12_mid_value, a.level13_events,
           b.level13_events);
    printf("ticks until +16 read 0 after a DMA command (most): A %d, B %d (%s)\n",
           a.ticks_dma_command_busy, b.ticks_dma_command_busy,
           b.busy_cmd ? b.busy_cmd : "-");
    for (int i = 0; i < 2; i++)
    {
        Card *c = (i == 0) ? &a : &b;
        printf("%s: level 13 without frame end: %d; +10 read then:", c->name, c->level13_other);
        for (int k = 0; k < c->level13_other && k < 8; k++)
        {
            printf(" %06o", (unsigned)c->level13_other_rrts[k]);
        }
        printf("\n");
    }

    close(s_adapter.fd);
    dev_destroy(a.dev); /* stops and joins the modem worker */
    free(a.dev);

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
