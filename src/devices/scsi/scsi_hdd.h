/*
 * nd100x - ND-100 emulator
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * scsi_hdd.h - SCSI hard disk target (CDB decode + block I/O)
 *
 * Ported from RetroCore:
 *   <RetroCore>\Emulated.HW\Common\SCSI\SCSIHDD.cs
 *   <RetroCore>\Emulated.HW\Common\SCSI\SCSIHDDMicropolis.cs
 *
 * The two are folded into one target here: the C# split exists only because
 * SCSIHDDMicropolis subclasses SCSIHDD to override INQUIRY, REQUEST SENSE,
 * SEEK(6), RESERVE(6) and the vendor commands. In C there is a single
 * scsi_command() with the Micropolis behaviour applied, since the ND path never
 * instantiates a bare SCSIHDD.
 *
 * Block I/O goes through the owning Device's machine block callbacks
 * (machine_block_read / machine_block_write), exactly like the SMD controller -
 * this target never opens a file itself. RetroCore's SCSIHDDImage.cs is
 * therefore NOT ported.
 */

#ifndef SCSI_HDD_H
#define SCSI_HDD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "scsi_device.h"
#include "disk_scsi.h"

/* SCSI command opcodes (SCSIEnums.cs SCSICommands) - only those the disk
 * target decodes. */
// clang-format off
#define SC_TEST_UNIT_READY             0x00
#define SC_REQUEST_SENSE               0x03
#define SC_FORMAT_UNIT                 0x04
#define SC_REASSIGN_BLOCKS             0x07
#define SC_READ_6                      0x08
#define SC_WRITE_6                     0x0A
#define SC_SEEK_6                      0x0B
#define SC_INQUIRY                     0x12
#define SC_MODE_SELECT_6               0x15
#define SC_RESERVE_6                   0x16
#define SC_MODE_SENSE_6                0x1A
#define SC_START_STOP_UNIT             0x1B
#define SC_RECEIVE_DIAGNOSTIC_RESULTS  0x1C
#define SC_SEND_DIAGNOSTIC             0x1D
#define SC_READ_CAPACITY               0x25
#define SC_READ_10                     0x28
#define SC_WRITE_10                    0x2A
#define SC_VERIFY_10                   0x2F
#define SC_WRITE_BUFFER                0x3B
#define SC_READ_BUFFER                 0x3C
// clang-format on

/* Micropolis vendor-specific commands. */
// clang-format off
#define SC_INIT_DRIVE_PARAMS           0x0C
#define SC_FORMAT_ALT_TRACK            0x0E
#define SC_WRITE_SECTOR_BUFFER         0x0F
#define SC_READ_SECTOR_BUFFER          0x10
// clang-format on

#define SCSI_HDD_MAX_SECTOR_BYTES 1024
#define SCSI_HDD_INQUIRY_SIZE     56

/* The drive's data buffer, the one WRITE BUFFER fills and READ BUFFER returns.
 * Micropolis 1370 Series product description, document 101689 rev D, section
 * 1.1: "16-kilobyte dual-ported data buffer with parity". The READ BUFFER
 * header reports this as the buffer capacity. Whether the real drive reports
 * the whole 16384 bytes or keeps part of it back is not known: the command
 * details are in Micropolis document 110011, which has not been found. */
#define SCSI_HDD_DATA_BUFFER_BYTES 16384

/* READ BUFFER / WRITE BUFFER combined header and data mode (000b): a four-byte
 * header comes before the buffer data (SCSI-2 X3T9.2/86-109 sections 8.2.12.1
 * and 8.2.17.1, the CCS modes the 1370 series answers to). */
#define SCSI_HDD_BUFFER_HEADER_BYTES 4

/* The four mode pages of the drive, as MODE SENSE sends them: page code, page
 * length, then the fields. Micropolis 1370 Series product description,
 * document 101689 rev D, Appendix B: "The 1370 Series supports four pages":
 *   page 1 error recovery         length 06h (8 bytes in all)
 *   page 2 disconnect/reconnect   length 0Ah (12 bytes)
 *   page 3 format parameters      length 16h (24 bytes)
 *   page 4 drive geometry         length 12h (20 bytes)
 * SCSI_HDD_MODE_PAGE_BYTES is room for the longest one. */
#define SCSI_HDD_MODE_PAGE_BYTES 24
#define SCSI_HDD_MODE_PAGES      4 /* index = page code - 1 */

/* MODE SELECT(6) parameter list length is one CDB byte, so at most 255. */
#define SCSI_HDD_MODE_SELECT_MAX 255

/* FORMAT UNIT with FmtData = 1: the defect list header that comes first in
 * the DATA OUT phase (SCSI-2 section 8.2.1.1). */
#define SCSI_HDD_DEFECT_HEADER_BYTES 4

/* REASSIGN BLOCKS defect list (SCSI-2 section 9.2.10, table 130): a header with
 * the list length in bytes 2-3, then one block number per descriptor. */
#define SCSI_HDD_REASSIGN_HEADER_BYTES     4
#define SCSI_HDD_REASSIGN_DESCRIPTOR_BYTES 4

// clang-format off
typedef struct {
    SCSITarget target;      /* must be first - SCSITarget.impl points back here */

    /* The owning ND-3201 controller Device, used only to reach
     * blockCallbacks.readFunc / writeFunc / diskInfoFunc. */
    struct Device *owner;
    int unit;               /* SCSI id, also the drive unit for the callbacks */

    SCSIDiskInfo hdinfo;

    int  lba;               /* LBA of the current command */
    int  cur_lba;           /* LBA currently held in sectorData, -1 = none */
    int  blocks;            /* transfer length of the current command */

    uint8_t sectorData[SCSI_HDD_MAX_SECTOR_BYTES];
    bool    sectorDataValid;

    /* WRITE BUFFER / READ BUFFER memory (see SCSI_HDD_DATA_BUFFER_BYTES).
     * Never touches the medium. */
    uint8_t dataBuffer[SCSI_HDD_DATA_BUFFER_BYTES];

    /* Mode pages 1 to 4, current and saved values. MODE SELECT changes the
     * current values of the fields the drive lets the host change; FORMAT
     * UNIT keeps the current values as the saved ones; a reset puts the saved
     * values back into the current ones. Kept in memory only: they start as
     * the default values each time the emulator starts, and the disk image
     * never holds them. The image layout does not depend on them - a block
     * number maps to a file offset the same way whatever they say. */
    uint8_t modeCurrent[SCSI_HDD_MODE_PAGES][SCSI_HDD_MODE_PAGE_BYTES];
    uint8_t modeSaved[SCSI_HDD_MODE_PAGES][SCSI_HDD_MODE_PAGE_BYTES];

    /* MODE SELECT parameter list, filled by the DATA OUT phase and applied
     * when its last byte arrives. */
    uint8_t modeSelectData[SCSI_HDD_MODE_SELECT_MAX];
    int     modeSelectLength;

    /* FORMAT UNIT defect list header (FmtData = 1). */
    uint8_t defectHeader[SCSI_HDD_DEFECT_HEADER_BYTES];

    /* REASSIGN BLOCKS: the header, then each descriptor, as they arrive. */
    uint8_t reassignBytes[SCSI_HDD_REASSIGN_DESCRIPTOR_BYTES];
    bool    reassignInList;  /* the header is in, the descriptors are coming */
    int     reassignLength;  /* defect list length from the header */

    bool    verifyDiffers;   /* VERIFY: a byte of the current block was not the same */

    uint8_t inquiry_data[SCSI_HDD_INQUIRY_SIZE];
} SCSIHDDDevice;
// clang-format on

/**
 * @brief Attach a hard disk target to the bus at scsi_id, backed by owner's
 *        block callbacks on the given unit.
 * @param hdd Device state to initialize; zeroed and filled in.
 * @param bus SCSI bus to attach the target to.
 * @param scsi_id SCSI id the target answers to.
 * @param owner Block device whose callbacks back this SCSI target.
 * @param unit Unit number on owner to read/write sectors from.
 * @param diskType Drive geometry/identity to report (see disk_scsi.h).
 */
void scsi_hdd_init(SCSIHDDDevice *hdd, SCSIBus *bus, uint8_t scsi_id, struct Device *owner,
                   int unit, SCSIDiskType disk_type);


#endif // SCSI_HDD_H
