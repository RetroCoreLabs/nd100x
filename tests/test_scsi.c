/*
 * test_scsi.c - the ND-3201 / ND-3204 SCSI controller's control word.
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * Two control-word bits were found missing against RetroCore
 * NDBusDiscControllerSCSI.cs and are what this file pins down:
 *
 *   bit 10 (Reset SCSI bus) must leave the controller ready for transfer.
 *          Without it the card comes out of SCSI_Reset with ready false and
 *          only bit 4 can ever set it, so a driver that resets the bus and
 *          polls RSTAU bit 3 waits forever.
 *   bit 2  (Activate) must restart the DMA byte counters, because their
 *          PARITY chooses the high or low half of the ND word. A stale odd
 *          count makes the next transfer's first byte land in the low half.
 *
 * And test mode (bit 3): the memory cycle happens on the RLMAR read, at the
 * MAR before it moves on, and only with DMA enable (bit 5) set. Found by
 * SCSI-TV-B00 adapter test 3, the former BUGS.md C1.
 *
 * device_scsi.c is INCLUDED rather than linked: dma_bytes_read and
 * dma_bytes_written live in SCSIData, which is file-local, and the parity bug
 * is not observable from outside the card without a full NCR transfer. Reading
 * the counters directly tests the actual fix rather than a proxy for it.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>

#include "../src/cpu/cpu_types.h"
#include "scsi/device_scsi.c"

/* Stubs for what device.c's DMA helpers reference. The control word's test-mode
 * path does one PIO word through them, and the autoload test reads back what
 * the card planted, so the stub keeps a small ND memory (words 0-7777 octal).
 * Linking the CPU in would mean a failure could come from anywhere. Writes
 * outside the window are counted, so a stray address cannot pass silently. */
#define TEST_MEM_WORDS 010000
static uint16_t s_mem[TEST_MEM_WORDS];
static int s_mem_out_of_range = 0;

Nd100Cpu g_nd100_cpu;
int mms_read_physical_memory(int addr, bool priv)
{
    (void)priv;
    if (addr < 0 || addr >= TEST_MEM_WORDS)
    {
        s_mem_out_of_range++;
        return 0;
    }
    return s_mem[addr];
}
void mms_write_physical_memory(int addr, uint16_t v, bool priv)
{
    (void)priv;
    if (addr < 0 || addr >= TEST_MEM_WORDS)
    {
        s_mem_out_of_range++;
        return;
    }
    s_mem[addr] = v;
}

static int s_failed = 0;
static int s_checks = 0;

#define CHECK(cond, msg)                                                                 \
    do                                                                                   \
    {                                                                                    \
        s_checks++;                                                                      \
        if (!(cond))                                                                     \
        {                                                                                \
            printf("  FAIL: %s (%s:%d)\n", (msg), __FILE__, __LINE__);                   \
            s_failed++;                                                                  \
        }                                                                                \
    } while (0)

/* The control word and the status word, by their offsets from the card's base. */
#define WCONT_OFFSET 5
#define RSTAU_OFFSET 4

static uint16_t scsi_read_status(Device *card)
{
    return card->Read(card, (int)(card->startAddress + RSTAU_OFFSET));
}

static void scsi_write_ctrl(Device *card, uint16_t value)
{
    card->Write(card, (int)(card->startAddress + WCONT_OFFSET), value);
}

int main(void)
{
    printf("ND-100 SCSI controller control-word tests\n");
    printf("=========================================\n\n");

    Device *card = scsi_create_device(0);
    CHECK(card != NULL, "a card is created");
    if (card == NULL)
    {
        return 1;
    }

    /* The thumbwheel decode, so a wrong base would not be mistaken for a
     * control-word failure below. */
    CHECK(card->startAddress == 0144300, "thumbwheel 0 puts the card at 144300");
    CHECK(card->identCode == 0140440, "with ident code 140440B");
    CHECK(card->interruptLevel == 11, "on interrupt level 11");

    SCSIData *data = (SCSIData *)card->deviceData;

    /* ---- bit 10: Reset SCSI bus leaves the controller ready ---- */

    scsi_reset(card);
    CHECK((scsi_read_status(card) & SCSI_STAT_READY_FOR_TRANSFER) == 0,
          "after master clear the card is NOT ready for transfer");

    scsi_write_ctrl(card, SCSI_CTRL_RESET_SCSI_BUS);
    CHECK(data->resetOnSCSIBus, "control word bit 10 is recorded");
    CHECK((scsi_read_status(card) & SCSI_STAT_READY_FOR_TRANSFER) != 0,
          "resetting the SCSI bus leaves the card ready for transfer");

    /* Clear Device does the same, and did so before the fix - checked so that a
     * regression can be told apart from the bit-10 path. */
    scsi_reset(card);
    scsi_write_ctrl(card, SCSI_CTRL_CLEAR_DEVICE);
    CHECK((scsi_read_status(card) & SCSI_STAT_READY_FOR_TRANSFER) != 0,
          "Clear Device also leaves the card ready for transfer");

    /* ---- any control-word write leaves the card ready, and interrupts ----
     *
     * This is the sequence TPE CONFIGURATION D05 actually performs: control
     * word 1 (enable interrupt, activate CLEAR), then a poll of RSTAU bit 3.
     * Before the fix the card answered 1 (interrupt-enabled only) forever and
     * TPE printed "Device never ready for transfer / Expected identcode
     * 140440B". */

    scsi_reset(card);
    scsi_write_ctrl(card, SCSI_CTRL_ENABLE_INTERRUPT);
    CHECK((scsi_read_status(card) & SCSI_STAT_READY_FOR_TRANSFER) != 0,
          "TPE: control word 1 leaves the card ready for transfer");
    CHECK((card->interruptBits & (1u << 11)) != 0,
          "TPE: and raises the level 11 interrupt");
    CHECK(card->Ident(card, 11) == 0140440,
          "TPE: IDENT on level 11 answers 140440B");
    CHECK((card->interruptBits & (1u << 11)) == 0,
          "TPE: the ident clears the interrupt request");

    /* Activate wins: a transfer in progress is not ready for transfer. */
    scsi_reset(card);
    scsi_write_ctrl(card, (uint16_t)(SCSI_CTRL_ENABLE_INTERRUPT | SCSI_CTRL_ACTIVATE));
    CHECK((scsi_read_status(card) & SCSI_STAT_READY_FOR_TRANSFER) == 0,
          "a control word with activate set is NOT ready for transfer");

    /* ---- bit 2: Activate restarts the DMA byte counters ---- */

    scsi_reset(card);
    CHECK(data->dma_bytes_read == 0 && data->dma_bytes_written == 0,
          "master clear zeroes both DMA byte counters");

    /* An ODD count is the one that matters: parity picks the word half. */
    data->dma_bytes_read    = 7;
    data->dma_bytes_written = 3;

    scsi_write_ctrl(card, SCSI_CTRL_ACTIVATE);
    CHECK(data->active, "control word bit 2 activates the card");
    CHECK(!data->readyForTransfer, "activating clears ready-for-transfer");
    CHECK(data->dma_bytes_read == 0, "activating restarts the DMA read counter");
    CHECK(data->dma_bytes_written == 0, "activating restarts the DMA write counter");

    /* A control word WITHOUT activate must leave the counters alone: they
     * belong to the run that GO starts, not to every register write. */
    data->dma_bytes_read    = 5;
    data->dma_bytes_written = 5;
    scsi_write_ctrl(card, SCSI_CTRL_ENABLE_INTERRUPT);
    CHECK(data->dma_bytes_read == 5 && data->dma_bytes_written == 5,
          "a control word without activate does not touch the counters");

    /* ---- Test mode: the memory cycle happens on the RLMAR read ----
     *
     * NDInsight nd-scsi-3201.md "WCONT Bit 3: Test Mode": reading RLMAR in
     * test mode increments the MAR, and with DMA enable set a memory read or
     * write occurs. The sequences are the ones SCSI-TV-B00 adapter test 3
     * "DMA in test mode" sends (traced with --scsi-debug): control word first,
     * then WLMAR, WHMAR, WRDAT, then the RLMAR read. */

    /* Write direction, control word 150B (test + DMA enable + write memory). */
    scsi_reset(card);
    s_mem[0100] = 0177777;
    s_mem[0101] = 0177777;
    scsi_write_ctrl(card, (uint16_t)(SCSI_CTRL_TEST_MODE | SCSI_CTRL_DMA_ENABLE |
                                     SCSI_CTRL_WRITE_ND_MEMORY));
    card->Write(card, (int)(card->startAddress + SCSI_REG_WLMAR), 0100);
    card->Write(card, (int)(card->startAddress + SCSI_REG_WHMAR), 0);
    card->Write(card, (int)(card->startAddress + SCSI_REG_WRDAT), 012345);
    CHECK(s_mem[0100] == 0177777, "test mode: loading MAR and data moves no word yet");
    CHECK(card->Read(card, (int)(card->startAddress + SCSI_REG_RLMAR)) == 0100,
          "test mode: RLMAR returns the address before the increment");
    CHECK(s_mem[0100] == 012345, "test mode write: the RLMAR read writes the data register");
    CHECK(s_mem[0101] == 0177777, "test mode write: at the old MAR, not the new one");
    CHECK(data->memoryAddressLSB == 0101, "test mode: the RLMAR read moves the MAR on");

    /* Setting the control word alone must not touch memory, whatever the MAR. */
    s_mem[0101] = 0177777;
    scsi_write_ctrl(card, (uint16_t)(SCSI_CTRL_TEST_MODE | SCSI_CTRL_DMA_ENABLE |
                                     SCSI_CTRL_WRITE_ND_MEMORY));
    CHECK(s_mem[0101] == 0177777, "test mode: the control-word write does no memory cycle");

    /* Read direction, control word 50B: memory to the data register. */
    s_mem[0200] = 0100;
    scsi_write_ctrl(card, (uint16_t)(SCSI_CTRL_TEST_MODE | SCSI_CTRL_DMA_ENABLE));
    card->Write(card, (int)(card->startAddress + SCSI_REG_WLMAR), 0200);
    card->Write(card, (int)(card->startAddress + SCSI_REG_WHMAR), 0);
    card->Write(card, (int)(card->startAddress + SCSI_REG_WRDAT), 0);
    card->Read(card, (int)(card->startAddress + SCSI_REG_RLMAR));
    CHECK(card->Read(card, (int)(card->startAddress + SCSI_REG_REDAT)) == 0100,
          "test mode read: the RLMAR read loads the word at the MAR into REDAT");
    CHECK(data->memoryAddressLSB == 0201, "test mode read: and moves the MAR on");

    /* Test mode without DMA enable (control word 10B): the MAR still moves,
     * but no memory cycle happens in either direction. */
    s_mem[0300] = 0177777;
    scsi_write_ctrl(card, SCSI_CTRL_TEST_MODE);
    card->Write(card, (int)(card->startAddress + SCSI_REG_WLMAR), 0300);
    card->Write(card, (int)(card->startAddress + SCSI_REG_WRDAT), 054321);
    card->Read(card, (int)(card->startAddress + SCSI_REG_RLMAR));
    CHECK(s_mem[0300] == 0177777, "test mode without DMA enable: memory untouched");
    CHECK(card->Read(card, (int)(card->startAddress + SCSI_REG_REDAT)) == 054321,
          "test mode without DMA enable: REDAT keeps what WRDAT wrote");
    CHECK(data->memoryAddressLSB == 0301, "test mode without DMA enable: the MAR still moves");

    /* Outside test mode an RLMAR read is only a read. */
    scsi_write_ctrl(card, 0);
    card->Write(card, (int)(card->startAddress + SCSI_REG_WLMAR), 0400);
    card->Read(card, (int)(card->startAddress + SCSI_REG_RLMAR));
    CHECK(data->memoryAddressLSB == 0400, "outside test mode an RLMAR read does not move the MAR");
    CHECK(s_mem_out_of_range == 0, "test mode touches nothing outside ND 0-7777");

    /* ---- NCR 5386 Diagnostic (Data Turnaround) ----
     *
     * NCR 5385E data sheet MC-704 section 5.5.10: the result in Diagnostic
     * Status bits 6-3 is 0011 (good parity) when command bit 6 is off and
     * 0100 (bad parity) when it is on, whatever the data byte; Data Register
     * Full is on afterwards and the byte reads back. Section 4.5: loading the
     * command resets Data Register Full and Paused only, so Transfer Counter
     * Zero stays on while the counter is 0.
     *
     * The register sequence is the one SCSI-TV-B00 adapter test 5 sends
     * (traced with --scsi-debug): clear device, control register 4, command
     * 013B, one data byte, then the interrupt, aux and diagnostic registers.
     * It used to give 0000 for the even-parity bytes 0, 3 and 5 and aux 200B
     * (the former BUGS.md C3). Each byte 0-7 is tried so both parities are covered. */
    scsi_reset(card);
    scsi_write_ctrl(card, SCSI_CTRL_CLEAR_DEVICE);
    card->Read(card, (int)(card->startAddress + SCSI_REG_RITRG));
    card->Write(card, (int)(card->startAddress + SCSI_REG_WNCNT), 4);
    for (uint16_t b = 0; b < 8; b++)
    {
        card->Write(card, (int)(card->startAddress + SCSI_REG_WNCOM), 013);
        card->Write(card, (int)(card->startAddress + SCSI_REG_WNDAT), b);
        uint16_t irq = card->Read(card, (int)(card->startAddress + SCSI_REG_RITRG));
        uint16_t aux = card->Read(card, (int)(card->startAddress + SCSI_REG_RAUXS));
        uint16_t dst = card->Read(card, (int)(card->startAddress + SCSI_REG_RDIST));
        uint16_t dat = card->Read(card, (int)(card->startAddress + SCSI_REG_RNDAT));
        CHECK(irq == NCR_INT_FUNCTION_COMPLETE, "turnaround raises Function Complete");
        CHECK(aux == 0202, "turnaround, good parity: aux 202B (data full, counter zero)");
        CHECK(dst == 0230, "turnaround, good parity: diagnostic status 230B, for any byte");
        CHECK(dat == b, "turnaround: the byte reads back from the data register");
    }

    /* Command bit 6 on (113B): bad parity, still no aux parity error bit. */
    card->Write(card, (int)(card->startAddress + SCSI_REG_WNCOM), 0113);
    card->Write(card, (int)(card->startAddress + SCSI_REG_WNDAT), 1);
    card->Read(card, (int)(card->startAddress + SCSI_REG_RITRG));
    CHECK(card->Read(card, (int)(card->startAddress + SCSI_REG_RDIST)) == 0240,
          "turnaround, command bit 6 on: diagnostic status 240B (bad parity)");
    CHECK(card->Read(card, (int)(card->startAddress + SCSI_REG_RAUXS)) == 0202,
          "turnaround, bad parity: the aux parity error bit stays off");

    /* ---- Boot: the card's autoload plants the ROM's ND-100 SCSI driver ----
     *
     * Z80 ROM 45900E handler 0x15B6: ROM 0x15DF-0x1A86 -> ND 6000-7123, and
     * ROM 0x15DB-0x15DE (125001 006035, JMP I *+1 to 6035) -> ND 0-1. It reads
     * nothing from the disc: no disc callback is attached here on purpose.
     * The expected values were read from the ROM dump at the offsets named,
     * not from the table under test. */
    for (int i = 0; i < TEST_MEM_WORDS; i++)
    {
        s_mem[i] = 0177777;
    }
    s_mem_out_of_range = 0;
    data->unitType[0] = SCSI_UNIT_HDD;

    CHECK(card->Boot(card, 0) == 0, "boot returns start address 0");
    CHECK(s_mem[0] == 0125001, "ND 0 = 125001 (JMP I *+1), ROM 0x15DB");
    CHECK(s_mem[1] == 0006035, "ND 1 = 006035 (driver entry), ROM 0x15DD");
    CHECK(s_mem[2] == 0177777, "ND 2 is not written");
    CHECK(s_mem[05777] == 0177777, "ND 5777, just below the driver, is not written");
    CHECK(s_mem[06000] == 0, "ND 6000 = 000000, ROM 0x15DF");
    CHECK(s_mem[06014] == 0144300, "ND 6014 = 144300 (SCSI bus 1 base), ROM 0x15F7");
    CHECK(s_mem[06035] == 0044052, "ND 6035 = 044052 (LDA 6107), ROM 0x1619");
    CHECK(s_mem[06036] == 0146153, "ND 6036 = 146153 (COPY SA DB), ROM 0x161B");
    CHECK(s_mem[06264] == 0150415, "ND 6264 = 150415 (IOXT), ROM 0x1747");
    CHECK(s_mem[07123] == 0005130, "ND 7123 = 005130, last word, ROM 0x1A85");
    CHECK(s_mem[07124] == 0177777, "ND 7124, just past the driver, is not written");
    CHECK(s_mem_out_of_range == 0, "boot writes nothing outside ND 0-7777");

    printf("\n%d checks, %d failed\n", s_checks, s_failed);
    return s_failed == 0 ? 0 : 1;
}

/* device.c dev_dma_write goes through this (cpu_mms.c): a bus write, here the stub above. */
void mms_dma_write_physical_memory(int addr, uint16_t v);
void mms_dma_write_physical_memory(int addr, uint16_t v)
{
    mms_write_physical_memory(addr, v, false);
}
