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

/* ---- whole SCSI commands through the card's registers ------------------- */

/* The disc behind target 0: only its first blocks exist, every byte of block b
 * is made from b and its place, so a wrong or stale byte shows. */
#define TEST_DISC_BLOCKS 4
#define TEST_BLOCK_BYTES 1024
static uint8_t s_disc[TEST_DISC_BLOCKS][TEST_BLOCK_BYTES];

static int disc_read(Device *dev, uint8_t *buffer, size_t blocks, uint32_t lba, int unit)
{
    (void)dev;
    (void)unit;
    if (lba + blocks > TEST_DISC_BLOCKS)
    {
        return -1;
    }
    memcpy(buffer, s_disc[lba], blocks * TEST_BLOCK_BYTES);
    return (int)blocks;
}

static int disc_write(Device *dev, const uint8_t *buffer, size_t blocks, uint32_t lba, int unit)
{
    (void)dev;
    (void)unit;
    if (lba + blocks > TEST_DISC_BLOCKS)
    {
        return -1;
    }
    memcpy(s_disc[lba], buffer, blocks * TEST_BLOCK_BYTES);
    return (int)blocks;
}

static int disc_info(Device *dev, size_t *image_size, bool *is_write_protected, int unit)
{
    (void)dev;
    (void)unit;
    *is_write_protected = false;
    *image_size = sizeof(s_disc);
    return 0;
}

static void io_write(Device *card, uint32_t reg, uint16_t value)
{
    card->Write(card, card->startAddress + reg, value);
}

static uint16_t io_read(Device *card, uint32_t reg)
{
    return card->Read(card, card->startAddress + reg);
}

static void set_mar(Device *card, uint32_t word)
{
    io_write(card, SCSI_REG_WHMAR, (uint16_t)(word >> 16));
    io_write(card, SCSI_REG_WLMAR, (uint16_t)word);
}

/* Tick until the card asks for an interrupt; false if it never does. */
static bool wait_interrupt(Device *card)
{
    for (int i = 0; i < 100000; i++)
    {
        if ((card->interruptBits & (1u << 11)) != 0)
        {
            return true;
        }
        (void)card->Tick(card);
    }
    return false;
}

/* IDENT, as the level 11 driver does; the status word before it is returned. */
static uint16_t take_interrupt(Device *card)
{
    const uint16_t status = scsi_read_status(card);
    (void)card->Ident(card, 11);
    return status;
}

/* The bus phase the chip shows in its auxiliary status register. */
#define PHASE_MASK     (NCR_AUX_MSG | NCR_AUX_CD | NCR_AUX_IO)
#define PHASE_DATA_OUT 0
#define PHASE_DATA_IN  NCR_AUX_IO
#define PHASE_COMMAND  NCR_AUX_CD
#define PHASE_STATUS   (NCR_AUX_CD | NCR_AUX_IO)
#define PHASE_MSG_IN   (NCR_AUX_MSG | NCR_AUX_CD | NCR_AUX_IO)

/* One DMA run of `bytes` bytes from or to memory word `mar`: the order of
 * SINTRAN's DAOPH/DAIPH (IP-P2-SCSI-DRIV.NPL): address, byte count, NCR command
 * 224 (DMA + Transfer Info), then the control word. */
static bool dma_run(Device *card, uint32_t mar, uint32_t bytes, bool to_memory)
{
    set_mar(card, mar);
    io_write(card, SCSI_REG_WTCM, (uint16_t)((bytes >> 16) & 0xFFu));
    io_write(card, SCSI_REG_WTC2, (uint16_t)((bytes >> 8) & 0xFFu));
    io_write(card, SCSI_REG_WTCL, (uint16_t)(bytes & 0xFFu));
    io_write(card, SCSI_REG_WNCOM, 0224);
    scsi_write_ctrl(card,
                    (uint16_t)(SCSI_CTRL_ENABLE_INTERRUPT | SCSI_CTRL_ACTIVATE |
                               SCSI_CTRL_DMA_ENABLE | (to_memory ? SCSI_CTRL_WRITE_ND_MEMORY : 0)));
    return wait_interrupt(card);
}

/* Select target 0 without ATN and wait for its COMMAND phase. */
static bool select_target(Device *card)
{
    io_write(card, SCSI_REG_WDESI, 0);
    io_write(card, SCSI_REG_WNCOM, 011);
    scsi_write_ctrl(card, (uint16_t)(SCSI_CTRL_ENABLE_INTERRUPT | SCSI_CTRL_ACTIVATE));
    for (int i = 0; i < 4; i++)
    {
        if (!wait_interrupt(card))
        {
            return false;
        }
        (void)take_interrupt(card);
        (void)io_read(card, SCSI_REG_RITRG);
        if ((io_read(card, SCSI_REG_RAUXS) & PHASE_MASK) == PHASE_COMMAND)
        {
            return true;
        }
        scsi_write_ctrl(card, (uint16_t)(SCSI_CTRL_ENABLE_INTERRUPT | SCSI_CTRL_ACTIVATE));
    }
    return false;
}

/* The CDB is put in memory at word 0100, as the driver keeps it. */
static bool send_cdb(Device *card, const uint8_t *cdb, int len)
{
    for (int i = 0; i < len; i += 2)
    {
        s_mem[0100 + i / 2] = (uint16_t)((cdb[i] << 8) | cdb[i + 1]);
    }
    if (!select_target(card) || !dma_run(card, 0100, (uint32_t)len, false))
    {
        return false;
    }
    (void)take_interrupt(card);
    (void)io_read(card, SCSI_REG_RITRG);
    return true;
}

static void test_odd_byte_count(void)
{
    Device *card = scsi_create_device(0);
    card->blockCallbacks.readFunc = disc_read;
    card->blockCallbacks.writeFunc = disc_write;
    card->blockCallbacks.diskInfoFunc = disc_info;
    CHECK(scsi_set_unit_type(card, 0, SCSI_UNIT_HDD), "a disc target on SCSI ID 0");

    /* INQUIRY with allocation length 5: five bytes in, an odd count. The bytes
     * are 00 00 05 01 34 (scsihdd_command_inquiry). */
    static const uint8_t inquiry5[6] = {0x12, 0, 0, 0, 5, 0};
    for (int i = 0; i < 010; i++)
    {
        s_mem[0200 + i] = 0177777;
    }
    CHECK(send_cdb(card, inquiry5, 6), "INQUIRY: select and COMMAND phase");
    CHECK((io_read(card, SCSI_REG_RAUXS) & PHASE_MASK) == PHASE_DATA_IN, "then DATA IN");
    CHECK(dma_run(card, 0200, 5, true), "the DATA IN run ends with an interrupt");
    (void)take_interrupt(card);
    (void)io_read(card, SCSI_REG_RITRG);
    CHECK(s_mem[0200] == 0x0000 && s_mem[0201] == 0x0501, "bytes 1 to 4 are in two whole words");

    /* Sheet 24: a byte from the bus goes into latch 16E (high) or 15E (low) of
     * the data register; memory gets whole words only. So the fifth byte is in
     * the data register, memory is untouched and the address has not moved. */
    CHECK(io_read(card, SCSI_REG_RLMAR) == 0202, "the address counts the two whole words");
    CHECK(s_mem[0202] == 0177777, "the odd last byte is not in memory yet");
    CHECK((io_read(card, SCSI_REG_REDAT) >> 8) == 0x34, "it is the high byte of the data register");

    /* SINTRAN then does (IP-P2-SCSI-DRIV.NPL NEWPH, 070563): control word 150
     * (test mode, DMA enable, to memory) and a read of RLMAR, "FORCE LAST BYTE
     * TO MEMORY". */
    scsi_write_ctrl(card, 0150);
    CHECK(io_read(card, SCSI_REG_RLMAR) == 0202, "the forcing read gives the address of that word");
    CHECK((s_mem[0202] >> 8) == 0x34, "the odd last byte reaches memory, in the high half");
    CHECK(s_mem[0203] == 0177777, "and nothing after it");
    scsi_write_ctrl(card, 0);
    CHECK(io_read(card, SCSI_REG_RLMAR) == 0203, "the address has moved past it");

    dev_destroy(card);
    free(card);
}

/*
 * A memory cycle nobody answers (ND-06.016.01 sec II.4.2 and V.5: the bus
 * control unit ends it by timeout). Drawing 350007 sheet 23: SDMARES AND SERROR
 * makes DMAERR, which clears the busy flip-flop 14C (25C pin 9), so the card is
 * ready and interrupts if enabled (2A pin 4), and sets 2B: status bits 4 and 11
 * (sheet 21). ND-12.048 sec 4.3 says the same: bit 11 "BERROR (ND-100 Bus DMA
 * error)", "Gives Interrupt to ND-100 if bit 0 (Enable Interrupt) is set".
 */
static void test_dma_error(void)
{
    const uint16_t dma_error_bits = (1u << 4) | (1u << 11);
    Device *card = scsi_create_device(0);
    card->blockCallbacks.readFunc = disc_read;
    card->blockCallbacks.writeFunc = disc_write;
    card->blockCallbacks.diskInfoFunc = disc_info;
    (void)scsi_set_unit_type(card, 0, SCSI_UNIT_HDD);

    /* Memory to the SCSI bus: the CDB is where there is no memory. */
    CHECK(select_target(card), "target 0 selected");
    CHECK(dma_run(card, TEST_MEM_WORDS, 6, false), "read from absent memory: an interrupt");
    uint16_t st = take_interrupt(card);
    CHECK((st & dma_error_bits) == dma_error_bits, "status bits 4 and 11 are on");
    CHECK((st & SCSI_STAT_READY_FOR_TRANSFER) != 0 && (st & SCSI_STAT_ACTIVE) == 0,
          "the card is ready and not busy");
    CHECK((st & SCSI_STAT_INTERRUPT_FROM_NCR) == 0, "the interrupt is not the chip's");
    CHECK(io_read(card, SCSI_REG_RTCL) == 6, "no byte went to the chip");
    CHECK((scsi_read_status(card) & dma_error_bits) == dma_error_bits,
          "reading the status word does not clear the error");
    scsi_write_ctrl(card, 0);
    CHECK((scsi_read_status(card) & dma_error_bits) == 0,
          "the next control word clears it (sheet 23, 11C to 2B pin 1)");

    /* The chip still asked for a byte when the DMA was cut off. A master clear
     * resets the chip and a reset of the SCSI bus (control bit 10) the disc, which
     * was waiting for its command. The next DMA run on the same card works again. */
    static const uint8_t inquiry6[6] = {0x12, 0, 0, 0, 6, 0};
    scsi_reset(card);
    scsi_write_ctrl(card, SCSI_CTRL_RESET_SCSI_BUS);
    (void)wait_interrupt(card);
    scsi_write_ctrl(card, 0);
    (void)take_interrupt(card);
    (void)io_read(card, SCSI_REG_RITRG);
    CHECK(send_cdb(card, inquiry6, 6), "after both resets: select and COMMAND phase");
    CHECK(dma_run(card, 0300, 6, true), "and a DMA run that ends with an interrupt");
    st = take_interrupt(card);
    CHECK((st & dma_error_bits) == 0, "without an error");
    CHECK(s_mem[0300] == 0 && s_mem[0301] == 0x0501, "with its words in memory");

    dev_destroy(card);
    free(card);

    /* The SCSI bus to memory: two words fit, the third has no memory. */
    card = scsi_create_device(0);
    card->blockCallbacks.readFunc = disc_read;
    card->blockCallbacks.writeFunc = disc_write;
    card->blockCallbacks.diskInfoFunc = disc_info;
    (void)scsi_set_unit_type(card, 0, SCSI_UNIT_HDD);
    static const uint8_t inquiry36[6] = {0x12, 0, 0, 0, 36, 0};
    CHECK(send_cdb(card, inquiry36, 6), "INQUIRY: select and COMMAND phase");
    CHECK(dma_run(card, TEST_MEM_WORDS - 2, 36, true), "write past the end: an interrupt");
    st = take_interrupt(card);
    CHECK((st & dma_error_bits) == dma_error_bits, "status bits 4 and 11 are on");
    CHECK(s_mem[TEST_MEM_WORDS - 2] == 0 && s_mem[TEST_MEM_WORDS - 1] == 0x0501,
          "the two words that have memory are there");
    CHECK(((SCSIData *)card->deviceData)->dma_bytes_written == 6,
          "and the card took no byte from the chip after the failing word");

    /* Without interrupt enable the same end gives no interrupt. */
    scsi_reset(card);
    CHECK((scsi_read_status(card) & dma_error_bits) == 0, "master clear: no error");
    scsi_write_ctrl(card, 0150);
    set_mar(card, TEST_MEM_WORDS);
    (void)io_read(card, SCSI_REG_RLMAR);
    st = scsi_read_status(card);
    CHECK((st & dma_error_bits) == dma_error_bits, "a test mode cycle on absent memory: the error");
    CHECK((card->interruptBits & (1u << 11)) == 0, "and no interrupt when it is not enabled");

    dev_destroy(card);
    free(card);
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
    /* Drawing 350007 (card 3207), sheet 23: SMC, the master clear pulse, clears
     * the busy flip-flop 14C through 25C; its Q output is status bit 2 (busy)
     * and its inverted output is status bit 3 (ready for transfer). (The test
     * said NOT ready before, as the emulator did.) */
    CHECK((scsi_read_status(card) & SCSI_STAT_READY_FOR_TRANSFER) != 0,
          "after master clear the card is ready for transfer (sheet 23, 14C)");
    CHECK((scsi_read_status(card) & SCSI_STAT_ACTIVE) == 0, "after master clear it is not busy");
    CHECK((card->interruptBits & (1u << 11)) == 0,
          "after master clear the interrupt is not enabled, so none is given");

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

    dev_destroy(card);
    free(card);

    test_odd_byte_count();
    test_dma_error();

    printf("\n%d checks, %d failed\n", s_checks, s_failed);
    return s_failed == 0 ? 0 : 1;
}

/* device.c dev_dma_write goes through this (cpu_mms.c): a bus write, here the stub above. */
void mms_dma_write_physical_memory(int addr, uint16_t v);
void mms_dma_write_physical_memory(int addr, uint16_t v)
{
    mms_write_physical_memory(addr, v, false);
}

/* device.c dev_dma_memory_answers asks this (cpu_mms.c): is there memory at the address? */
bool mms_dma_memory_answers(int addr);
bool mms_dma_memory_answers(int addr)
{
    return addr >= 0 && addr < TEST_MEM_WORDS;
}
