/*
 * loki_discs_core.c - makes LOKI's SMD and floppy controllers for loki_discs.c.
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

nd_device *loki_make_smd(uint8_t thumbwheel, const nd_bus_hal *hal, nd_dma_engine *dma,
                         nd_storage_queue *queue);
nd_device *loki_make_floppy(uint8_t thumbwheel, const nd_bus_hal *hal, nd_dma_engine *dma,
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
