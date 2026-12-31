/*
 * loki_discs.c - LOKI's disc controllers in nd100x, in place of its own.
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The program nd100x_loki_discs is nd100x with this file in it: the linker sends the
 * calls that make the SMD, floppy, Winchester and SCSI controllers here (--wrap,
 * tests/CMakeLists.txt). Everything else - processor, memory, disc images - is
 * nd100x's. So SINTRAN and ND's test programs run on the same C files as the LOKI
 * card (the NDDeviceCore library).
 *
 * SCSI: discs and tapes. A tape image is as long as the tape, a blank one is a file
 * full of FF bytes (the same as for nd100x's own tape, tape_image.h).
 *
 * The machine is started as an ND-100 starts itself, see mass_load().
 *
 * As on the card there is ONE DMA engine for all controllers, and each controller
 * has its own queue to the disc. tick() is called after every ND-100 instruction.
 *
 * The clock is nd100x's: an instruction is one tick, 1.9 us. An IOX nobody answers
 * holds the bus until its timeout, and the DMA gets one word meanwhile (ND-06.015.02
 * sec 4.2, 6.6.2): see bus_held(). DISC-TEMA FUNCTION test 5 needs that.
 *
 *   LOKI_SMD_TYPE   smd15 (default, as on the card) | ecc
 *   LOKI_DISC_WAIT  instructions a disc access takes; default 500 (about 1 ms, an SD card)
 *   LOKI_DISC_PAUSE instructions every 20th write takes on top of that; default 0 (an SD card
 *                   now and then keeps a write waiting: 527500 is a second)
 *   LOKI_DISC_TRACE a file that gets one line per register access of the controllers
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cpu_types.h"
#include "devices_types.h"

#include "devices_protos.h"

#include "nd_device.h"
#include "nd_dma.h"
#include "nd_storage.h"

/* loki_discs_core.c */
nd_device *loki_make_smd(uint8_t thumbwheel, const nd_bus_hal *hal, nd_dma_engine *dma,
                         nd_storage_queue *queue);
nd_device *loki_make_floppy(uint8_t thumbwheel, const nd_bus_hal *hal, nd_dma_engine *dma,
                            nd_storage_queue *queue);
nd_device *loki_make_winchester(uint8_t thumbwheel, const nd_bus_hal *hal, nd_dma_engine *dma,
                                nd_storage_queue *queue);
nd_device *loki_make_scsi(uint8_t thumbwheel, const nd_bus_hal *hal, nd_dma_engine *dma,
                          nd_storage_queue *queue);
void loki_floppy_with_scsi(nd_device *floppy);
bool loki_connect_scsi_disc(nd_device *card, uint8_t id, const nd_bus_hal *hal,
                            nd_storage_queue *queue);
bool loki_connect_scsi_tape(nd_device *card, uint8_t id, const nd_bus_hal *hal,
                            nd_storage_queue *queue);

uint16_t __real_devmgr_read(uint32_t address);
void __real_devmgr_write(uint32_t address, uint16_t value);
uint16_t __wrap_devmgr_read(uint32_t address);
void __wrap_devmgr_write(uint32_t address, uint16_t value);
Device *__wrap_smd_create_device(uint8_t thumbwheel);
Device *__wrap_floppy_dma_create_device(uint8_t thumbwheel);
Device *__wrap_wd_create_winchester_device(uint8_t thumbwheel);
Device *__wrap_scsi_create_device(uint8_t thumbwheel);
bool __wrap_scsi_set_unit_type(Device *dev, int unit, SCSIUnitType type);

typedef enum
{
    CARD_SMD,
    CARD_FLOPPY,
    CARD_WINCHESTER,
    CARD_SCSI
} card_kind;

static const char *const CARD_NAME[] = { "SMD", "floppy", "Winchester", "SCSI" };

typedef struct
{
    nd_device       *core;
    nd_storage_dev   disc;
    nd_storage_queue queue;
    unsigned         wait;      /* instructions left of the access under way */
    bool             busy;
} loki_card;

/* --- ND memory ------------------------------------------------------------- */

static struct
{
    bool     busy;
    bool     err;
    uint16_t data;
} s_word;

static nd_dma_engine s_dma;
static Device       *s_dma_owner;   /* the card whose tick moves the engine */
static unsigned      s_disc_wait = 500;
static unsigned      s_disc_pause;
static unsigned      s_writes;
static FILE         *s_trace;

static bool mem_start(void *ctx, uint32_t address, bool is_write, uint16_t wdata)
{
    (void)ctx;
    if (s_word.busy)
        return false;
    s_word.busy = true;
    s_word.err  = false;
    if (is_write)
    {
        /* dev_dma_write() does not tell when no memory answers */
        s_word.err = Dbg_ReadPhysicalMemory(address & 0xFFFFFFu) < 0;
        if (!s_word.err)
            dev_dma_write(address, wdata);
    }
    else
    {
        const int32_t v = dev_dma_read(address);
        s_word.err  = v < 0;
        s_word.data = (uint16_t)v;
    }
    return true;
}

static bool mem_poll(void *ctx, uint16_t *out_rdata, bool *out_err)
{
    (void)ctx;
    if (!s_word.busy)
        return false;
    s_word.busy = false;
    if (out_rdata != NULL)
        *out_rdata = s_word.data;
    if (out_err != NULL)
        *out_err = s_word.err;
    return true;
}

static bool mem_busy(void *ctx)
{
    (void)ctx;
    return s_word.busy;
}

/* --- time on the bus ---------------------------------------------------------- */

/* A memory cycle of the processor (450 ns) and one of the DMA (550 ns) take turns: two
 * words in an instruction of 1.9 us. The engine asks for a word in one tick and takes
 * it in the next. */
#define ENGINE_TICKS_PER_WORD    2u
#define WORDS_PER_INSTRUCTION    2u

/* The 10 us timeout of an IOX without an answer, in thirds of an instruction (5.3). */
#define IOX_TIMEOUT_THIRDS       16u

static uint64_t s_now;          /* instructions */
static unsigned s_thirds;       /* of the time not yet in s_now */
static unsigned s_held;         /* unanswered IOX in the instruction under way */

static uint64_t bus_ticks(void *ctx)
{
    (void)ctx;
    return s_now;
}

static void bus_held(uint32_t address)
{
    if (devmgr_get_device_by_address(address) == NULL)
    {
        s_held++;
    }
}

uint16_t __wrap_devmgr_read(uint32_t address)
{
    bus_held(address);
    return __real_devmgr_read(address);
}

void __wrap_devmgr_write(uint32_t address, uint16_t value)
{
    bus_held(address);
    __real_devmgr_write(address, value);
}

/* One instruction further: the clock, and the words the DMA got the bus for. */
static void bus_instruction(void)
{
    unsigned n = (s_held > 0u) ? s_held : WORDS_PER_INSTRUCTION;

    s_thirds += s_held * IOX_TIMEOUT_THIRDS;
    s_now += 1u + (s_thirds / 3u);
    s_thirds %= 3u;
    s_held = 0u;
    for (n *= ENGINE_TICKS_PER_WORD; n > 0u; n--)
    {
        (void)nd_dma_engine_tick(&s_dma);
    }
}

static const nd_bus_hal s_hal = {
    .dma_start = mem_start,
    .dma_poll  = mem_poll,
    .dma_busy  = mem_busy,
    .ticks     = bus_ticks,
};

/* --- disc images: nd100x's, in bytes ---------------------------------------- */

static bool disc_info(void *ctx, uint8_t unit, uint64_t *size, bool *read_only, bool *attached)
{
    Device *dev = ctx;
    size_t  bytes = 0;
    bool    ro = true;
    const bool there = dev->blockCallbacks.diskInfoFunc != NULL &&
                       dev->blockCallbacks.diskInfoFunc(dev, &bytes, &ro, unit) >= 0 && bytes > 0;

    if (size != NULL)
        *size = there ? bytes : 0u;
    if (read_only != NULL)
        *read_only = ro;
    if (attached != NULL)
        *attached = there;
    return true;
}

static bool disc_start(void *ctx, nd_storage_request *req)
{
    Device    *dev = ctx;
    loki_card *c   = dev->deviceData;

    (void)req;
    if (c->busy)
        return false;
    c->busy = true;
    c->wait = s_disc_wait;
    if (req->op == ND_STORAGE_WRITE_BLOCK && ++s_writes % 20u == 0u)
    {
        c->wait += s_disc_pause;
        if (s_trace != NULL && s_disc_pause > 0u)
            fprintf(s_trace, "PAUSE write %u, %u instructions\n", s_writes, c->wait);
    }
    return true;
}

static bool disc_poll(void *ctx, nd_storage_request *req)
{
    Device    *dev = ctx;
    loki_card *c   = dev->deviceData;
    uint64_t   size = 0;
    bool       ro = true, there = false;
    int        rc = -1;

    if (!c->busy || c->wait > 0u)
        return false;
    c->busy = false;
    (void)disc_info(ctx, req->unit, &size, &ro, &there);
    dev->blockSizeBytes = 1;    /* so that nd100x's block numbers are byte numbers */
    if (there && req->position + req->byte_count <= size)
    {
        if (req->op == ND_STORAGE_READ_BLOCK)
            rc = dev->blockCallbacks.readFunc(dev, req->buffer, req->byte_count,
                                              (uint32_t)req->position, req->unit);
        else if (!ro)
            rc = dev->blockCallbacks.writeFunc(dev, req->buffer, req->byte_count,
                                               (uint32_t)req->position, req->unit);
    }
    req->error  = rc != (int)req->byte_count;
    req->result = req->error ? 0 : rc;
    return true;
}

static bool disc_busy(void *ctx)
{
    return ((loki_card *)((Device *)ctx)->deviceData)->busy;
}

/* --- the card seen from nd100x ------------------------------------------------ */

/* The core's interrupt bits (bit n = level n) onto nd100x's device. */
static void show_interrupts(Device *dev)
{
    const nd_device *core = ((loki_card *)dev->deviceData)->core;
    const bool       on   = (core->interrupt_bits & (1u << core->int_level)) != 0u;

    if (on != ((dev->interruptBits & (1u << dev->interruptLevel)) != 0u))
        dev_set_interrupt_status(dev, on, dev->interruptLevel);
}

static uint16_t card_tick(Device *dev)
{
    loki_card *c = dev->deviceData;

    if (c->wait > 0u)
        c->wait--;
    (void)c->core->vt->tick(c->core);
    if (dev == s_dma_owner)
        bus_instruction();
    nd_storage_queue_tick(&c->queue);
    show_interrupts(dev);
    return dev->interruptBits;
}

static uint16_t card_read(Device *dev, uint32_t address)
{
    loki_card     *c = dev->deviceData;
    const uint16_t v = c->core->vt->read(c->core, address);

    if (s_trace != NULL)
        (void)fprintf(s_trace, "R %06o %06o\n", (unsigned)address, (unsigned)v);
    show_interrupts(dev);
    return v;
}

static void card_write(Device *dev, uint32_t address, uint16_t value)
{
    loki_card *c = dev->deviceData;

    if (s_trace != NULL)
        (void)fprintf(s_trace, "W %06o %06o\n", (unsigned)address, (unsigned)value);
    c->core->vt->write(c->core, address, value);
    show_interrupts(dev);
}

static uint16_t card_ident(Device *dev, uint16_t level)
{
    loki_card     *c = dev->deviceData;
    const uint16_t code = c->core->vt->ident(c->core, level);

    if (s_trace != NULL && code != 0u)
        (void)fprintf(s_trace, "I %06o %06o\n", (unsigned)level, (unsigned)code);
    show_interrupts(dev);
    return code;
}

static void card_reset(Device *dev)
{
    loki_card *c = dev->deviceData;

    c->core->vt->reset(c->core);
    show_interrupts(dev);
}

/* --- the start of the machine ------------------------------------------------ */

#define MAX_CARDS 8
static Device *s_cards[MAX_CARDS];
static unsigned s_n_cards;

static Device *card_at(uint32_t address)
{
    unsigned i;

    for (i = 0; i < s_n_cards; i++)
        if (address >= s_cards[i]->startAddress && address <= s_cards[i]->endAddress)
            return s_cards[i];
    return NULL;
}

/* The controllers, for as long as so many ND-100 instructions take. */
static void cards_run(unsigned instructions)
{
    unsigned i;

    while (instructions-- > 0u)
        for (i = 0; i < s_n_cards; i++)
            (void)card_tick(s_cards[i]);
}

/* The ND-100's own load command, as its microcode does it (nd-120-delilah-K.uc, MASS;
 * 2xxxx& in the operator's communication, or the load switch). The same for every
 * disc: it only writes and reads registers, the controller does the rest. It tries
 * again for ever after an error; here it stops after some tries, with a message. */
static int mass_load(uint32_t base)
{
    static const uint8_t  REG[5]   = { 1, 1, 3, 7, 5 };
    static const uint16_t VALUE[5] = { 0, 0, 0, 02000, 4 };
    Device  *dev = card_at(base);
    unsigned i, attempt, wait;
    uint16_t status = 0;

    if (dev == NULL)
    {
        (void)fprintf(stderr, "load 2%04o&: no controller there\n", (unsigned)base);
        return -1;
    }
    for (attempt = 1; attempt <= 5u; attempt++)
    {
        for (i = 0; i < 5u; i++)
        {
            card_write(dev, base + REG[i], VALUE[i]);
            cards_run(2);
        }
        for (wait = 0; wait < 50000000u; wait++)
        {
            status = card_read(dev, base + 4u);
            if ((status & 4u) == 0u)
                break;
            cards_run(1);
        }
        (void)fprintf(stderr, "load 2%04o&: try %u, status %06o after %u looks\n",
                      (unsigned)base, attempt, (unsigned)status, wait);
        if ((status & 4u) == 0u && (status & 020u) == 0u)
            return 0;               /* the microcode starts at address 0 */
    }
    return -1;
}

static int smd_card_boot(Device *dev, int unit)
{
    return (unit == 0) ? mass_load(dev->startAddress) : -1;
}

static int winchester_card_boot(Device *dev, int unit)
{
    return (unit == 0) ? mass_load(dev->startAddress) : -1;
}

/* The floppy half of ND's SCSI card answers, at 1560. The program it puts into ND
 * memory chooses the disc, not we. */
static int scsi_card_boot(Device *dev, int unit)
{
    (void)dev;
    (void)unit;
    return mass_load(01560);
}

static Device *card_create(uint8_t thumbwheel, card_kind kind)
{
    Device     *dev = calloc(1, sizeof *dev);
    loki_card  *c   = calloc(1, sizeof *c);
    const char *e;

    if (dev == NULL || c == NULL)
    {
        free(dev);
        free(c);
        return NULL;
    }
    dev_init(dev, thumbwheel, DEVICE_CLASS_BLOCK, 1024);
    dev->deviceData = c;
    if (s_dma_owner == NULL)
    {
        if (!nd_dma_engine_init(&s_dma, &s_hal, NULL))
            return NULL;
        s_dma_owner = dev;
        e = getenv("LOKI_DISC_WAIT");
        if (e != NULL)
            s_disc_wait = (unsigned)strtoul(e, NULL, 10);
        e = getenv("LOKI_DISC_PAUSE");
        if (e != NULL)
            s_disc_pause = (unsigned)strtoul(e, NULL, 10);
        e = getenv("LOKI_DISC_TRACE");
        if (e != NULL)
            s_trace = fopen(e, "w");
    }
    c->disc = (nd_storage_dev){ disc_start, disc_poll, disc_busy, disc_info, dev };
    if (nd_storage_queue_init(&c->queue, &c->disc))
    {
        switch (kind)
        {
        case CARD_SMD:
            c->core = loki_make_smd(thumbwheel, &s_hal, &s_dma, &c->queue);
            dev->Boot = smd_card_boot;
            break;
        case CARD_FLOPPY:
            c->core = loki_make_floppy(thumbwheel, &s_hal, &s_dma, &c->queue);
            break;
        case CARD_WINCHESTER:
            c->core = loki_make_winchester(thumbwheel, &s_hal, &s_dma, &c->queue);
            dev->Boot = winchester_card_boot;
            break;
        case CARD_SCSI:
            c->core = loki_make_scsi(thumbwheel, &s_hal, &s_dma, &c->queue);
            dev->Boot = scsi_card_boot;
            break;
        }
    }
    if (c->core == NULL)
    {
        (void)fprintf(stderr, "LOKI %s controller %u: could not be made\n",
                      CARD_NAME[kind], (unsigned)thumbwheel);
        dev_destroy(dev);
        free(dev);
        return NULL;
    }
    (void)snprintf(dev->memoryName, sizeof dev->memoryName, "LOKI %s %o", CARD_NAME[kind],
                   (unsigned)c->core->start_address);
    dev->startAddress   = c->core->start_address;
    dev->endAddress     = c->core->end_address;
    dev->identCode      = c->core->ident_code;
    dev->interruptLevel = c->core->int_level;
    dev->Read       = card_read;
    dev->Write      = card_write;
    dev->Ident      = card_ident;
    dev->Tick       = card_tick;
    dev->Reset      = card_reset;
    dev->tickAlways = true;
    if (s_n_cards < MAX_CARDS)
        s_cards[s_n_cards++] = dev;
    if (card_at(01560) != NULL && card_at(0144300) != NULL)    /* as on the LOKI card */
        loki_floppy_with_scsi(((loki_card *)card_at(01560)->deviceData)->core);
    (void)fprintf(stderr, "[%s] IOX %o-%o ident %o level %u\n", dev->memoryName,
                  (unsigned)dev->startAddress, (unsigned)dev->endAddress, (unsigned)dev->identCode,
                  (unsigned)dev->interruptLevel);
    return dev;
}

Device *__wrap_smd_create_device(uint8_t thumbwheel)
{
    return card_create(thumbwheel, CARD_SMD);
}

Device *__wrap_floppy_dma_create_device(uint8_t thumbwheel)
{
    return card_create(thumbwheel, CARD_FLOPPY);
}

Device *__wrap_wd_create_winchester_device(uint8_t thumbwheel)
{
    return card_create(thumbwheel, CARD_WINCHESTER);
}

Device *__wrap_scsi_create_device(uint8_t thumbwheel)
{
    return card_create(thumbwheel, CARD_SCSI);
}

/* nd100x says which SCSI IDs have a drive, after the card is made. */
bool __wrap_scsi_set_unit_type(Device *dev, int unit, SCSIUnitType type)
{
    loki_card *c = dev->deviceData;
    bool       ok = false;

    if (unit >= 0 && unit <= 6)
    {
        if (type == SCSI_UNIT_HDD)
        {
            ok = loki_connect_scsi_disc(c->core, (uint8_t)unit, &s_hal, &c->queue);
        }
        else if (type == SCSI_UNIT_TAPE)
        {
            ok = loki_connect_scsi_tape(c->core, (uint8_t)unit, &s_hal, &c->queue);
        }
    }
    if (!ok)
    {
        (void)fprintf(stderr, "LOKI SCSI: ID %d not connected (discs and tapes only)\n", unit);
    }
    return ok;
}
