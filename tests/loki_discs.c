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
 * SCSI: discs only. A tape image grows when it is written, and disc_poll() below
 * never writes past the end of an image, so a tape is refused.
 *
 * As on the card there is ONE DMA engine for all controllers, and each controller
 * has its own queue to the disc. tick() is called after every ND-100 instruction.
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
#include "nd3201_autoload_rom.h"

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
bool loki_connect_scsi_disc(nd_device *card, uint8_t id, const nd_bus_hal *hal,
                            nd_storage_queue *queue);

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
    uint8_t          scsi_discs;    /* SCSI: bit n = there is a disc with ID n */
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

static const nd_bus_hal s_hal = {
    .dma_start = mem_start,
    .dma_poll  = mem_poll,
    .dma_busy  = mem_busy,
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
        nd_dma_engine_tick(&s_dma);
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

/* The load button, as nd100x's own SMD and Winchester: words from the start of the disc. */
static int load_from_disc(Device *dev, int unit, int words)
{
    uint8_t *b = calloc(2, (size_t)words);
    int      i, any = 0;

    dev->blockSizeBytes = 1;
    if (b == NULL ||
        dev->blockCallbacks.readFunc(dev, b, (size_t)words * 2u, 0, unit) != words * 2)
    {
        free(b);
        return -1;
    }
    for (i = 0; i < words; i++)
    {
        const uint16_t w = (uint16_t)(((unsigned)b[2 * i] << 8) | b[2 * i + 1]);
        any |= w;
        dev_dma_write((uint32_t)i, w);
    }
    free(b);
    return (any != 0) ? 0 : -1;
}

static int smd_card_boot(Device *dev, int unit)
{
    return load_from_disc(dev, unit, 2048);
}

static int winchester_card_boot(Device *dev, int unit)
{
    return load_from_disc(dev, unit, 1024);
}

/* As nd100x's own SCSI card: the program that the Z80 of the 3201 puts into ND memory. It
 * reads the disc itself, through the registers of the controller. LOKI's controller has no
 * Z80 side, so this part of a boot is NOT the LOKI card's. */
static int scsi_card_boot(Device *dev, int unit)
{
    const loki_card *c = dev->deviceData;
    unsigned         i;

    if (unit < 0 || unit > 6 || (c->scsi_discs & (1u << unit)) == 0u)
        return -1;
    for (i = 0; i < sizeof nd3201_autoload_driver_words / sizeof nd3201_autoload_driver_words[0]; i++)
        dev_dma_write(ND3201_AUTOLOAD_DRIVER_ADDR + i, nd3201_autoload_driver_words[i]);
    dev_dma_write(0, nd3201_autoload_addr0_words[0]);
    dev_dma_write(1, nd3201_autoload_addr0_words[1]);
    return 0;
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

    if (type != SCSI_UNIT_HDD || unit < 0 || unit > 6 ||
        !loki_connect_scsi_disc(c->core, (uint8_t)unit, &s_hal, &c->queue))
    {
        (void)fprintf(stderr, "LOKI SCSI: ID %d not connected (discs only)\n", unit);
        return false;
    }
    c->scsi_discs |= (uint8_t)(1u << unit);
    return true;
}
