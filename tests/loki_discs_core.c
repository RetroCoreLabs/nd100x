/*
 * loki_discs_core.c - makes LOKI's disc controllers for loki_discs.c.
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A file of its own because nd100x's floppy header and NDDeviceCore's use the same
 * constant names (FLOPPY_FUNC_READ_DATA ...): one C file cannot include both.
 */

#include <stdlib.h>
#include <string.h>

#include "nd_smd.h"
#include "nd_floppy_dma.h"
#include "nd_winchester.h"
#include "nd_scsi.h"
#include "nd_scsi_disc.h"
#include "nd_scsi_tape.h"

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

nd_device *loki_make_smd(uint8_t thumbwheel, const nd_bus_hal *hal, nd_dma_engine *dma,
                         nd_storage_queue *queue)
{
    nd_smd     *s = calloc(1, sizeof *s);
    const char *type = getenv("LOKI_SMD_TYPE");

    if (s == NULL || !nd_smd_init(s, thumbwheel, hal, NULL, dma, queue))
    {
        free(s);
        return NULL;
    }
    if (type != NULL && strcmp(type, "ecc") == 0)
        nd_smd_set_controller(s, ND_SMD_CTRL_ECC_DISC);
    return nd_smd_device(s);
}

nd_device *loki_make_floppy(uint8_t thumbwheel, const nd_bus_hal *hal, nd_dma_engine *dma,
                            nd_storage_queue *queue)
{
    nd_floppy_dma *f = calloc(1, sizeof *f);

    if (f == NULL || !nd_floppy_dma_init(f, thumbwheel, hal, NULL, dma, queue))
    {
        free(f);
        return NULL;
    }
    return nd_floppy_dma_device(f);
}

/* The floppy controller is the other half of the SCSI card: it answers 21560&. */
void loki_floppy_with_scsi(nd_device *floppy)
{
    nd_floppy_dma_set_scsi((nd_floppy_dma *)floppy, true);  /* base is its first member */
}

nd_device *loki_make_winchester(uint8_t thumbwheel, const nd_bus_hal *hal, nd_dma_engine *dma,
                                nd_storage_queue *queue)
{
    nd_winchester *w = calloc(1, sizeof *w);

    if (w == NULL || !nd_winchester_init(w, thumbwheel, hal, NULL, dma, queue))
    {
        free(w);
        return NULL;
    }
    return nd_winchester_device(w);
}

nd_device *loki_make_scsi(uint8_t thumbwheel, const nd_bus_hal *hal, nd_dma_engine *dma,
                          nd_storage_queue *queue)
{
    nd_scsi *s = calloc(1, sizeof *s);

    (void)queue;    /* the drives use it, not the card */
    if (s == NULL || !nd_scsi_init(s, thumbwheel, hal, NULL, dma))
    {
        free(s);
        return NULL;
    }
    return &s->base;
}

/* The image number in the queue is the drive's SCSI ID, as in nd100x. */
bool loki_connect_scsi_disc(nd_device *card, uint8_t id, const nd_bus_hal *hal,
                            nd_storage_queue *queue)
{
    nd_scsi      *s = (nd_scsi *)card;      /* base is its first member */
    nd_scsi_disc *d = calloc(1, sizeof *d);
    uint8_t      *buffer = calloc(1, ND_SCSI_DISC_BUFFER_BYTES);

    if (d == NULL || buffer == NULL ||
        !nd_scsi_disc_init(d, &s->bus, id, hal, NULL, queue, id, buffer) ||
        !nd_scsi_connect(s, &d->target))
    {
        free(buffer);
        free(d);
        return false;
    }
    return true;
}

/* The same for the tape streamer. */
bool loki_connect_scsi_tape(nd_device *card, uint8_t id, const nd_bus_hal *hal,
                            nd_storage_queue *queue)
{
    nd_scsi      *s = (nd_scsi *)card;      /* base is its first member */
    nd_scsi_tape *t = calloc(1, sizeof *t);
    uint8_t      *buffer = calloc(1, ND_SCSI_TAPE_BUFFER_BYTES);

    if (t == NULL || buffer == NULL ||
        !nd_scsi_tape_init(t, &s->bus, id, hal, NULL, queue, id, buffer) ||
        !nd_scsi_connect(s, &t->target))
    {
        free(buffer);
        free(t);
        return false;
    }
    return true;
}
