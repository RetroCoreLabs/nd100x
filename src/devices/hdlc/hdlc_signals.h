/*
 * hdlc_signals.h - The few COM5025 pins and registers the HDLC card's DMA path uses, one block per card.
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
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program (in the main directory of the nd100em
 * distribution in the file COPYING); if not, see <http://www.gnu.org/licenses/>.
 *
 * The HDLC card moves frames by DMA (hdlc_frame.c builds and checks them);
 * the COM5025 chip on the card only contributes a handful of signals that
 * SINTRAN reads in the status registers. This block models exactly those
 * signals, at signal level, and nothing of the chip's serial machinery: no
 * bit shifter, no bit stuffing, no chip checksum, no clock. Character-at-a-
 * time (programmed I/O) use of the chip is therefore not emulated: an IOX+5
 * write drops TBMT and nothing raises it again until a reset.
 *
 * The rules are the ones the old chip model followed, measured by
 * tests/test_hdlc_iox.c; see doc/com5025-removal.md.
 */

#ifndef HDLC_SIGNALS_H
#define HDLC_SIGNALS_H

#include <stdbool.h>
#include <stdint.h>

/* Receive status byte (IOX+2, DUMP DATA MODULE word 3), COM5025 layout. */
#define HDLC_RXS_RSOM 0x01u /* receiver start of message */
#define HDLC_RXS_REOM 0x02u /* receiver end of message */
#define HDLC_RXS_RAB  0x04u /* abort / go-ahead received */
#define HDLC_RXS_ROR  0x08u /* receiver overrun */
#define HDLC_RXS_ABC  0x70u /* assembled bit count */
#define HDLC_RXS_RERR 0x80u /* checksum error */

/* Bits an IOX+2 read or a receiver-enable fall clears (keeps RSOM and RERR). */
#define HDLC_RXS_CLEARED_BY_READ (HDLC_RXS_REOM | HDLC_RXS_RAB | HDLC_RXS_ROR | HDLC_RXS_ABC)

/* Transmitter control byte (IOX+7 / IOX+6). */
#define HDLC_TXC_TSOM 0x01u /* transmitter start of message */
#define HDLC_TXC_TERR 0x80u /* transmitter error: read-only, never set here */

/* The outputs. Each change is reported to the card through onChange. */
typedef enum
{
    HDLC_SIG_RXA,  /* receiver active -> receive transfer status bit 2 */
    HDLC_SIG_RSA,  /* receiver status available -> receive bit 1, level 13 check */
    HDLC_SIG_TXA,  /* transmitter active -> transmit bit 2, request-to-send logic */
    HDLC_SIG_TBMT, /* transmit buffer empty -> transmit bit 0, level 12 check */
    HDLC_SIG_TXU   /* transmitter underrun -> transmit bit 1, level 12 check */
} HdlcSignalOut;

typedef void (*HdlcSignalChanged)(void *context, HdlcSignalOut signal, bool value);

typedef struct HdlcSignals
{
    /* Inputs */
    bool rxe; /* receiver enable (IOX+11 bit 2, receiver DMA start) */
    bool txe; /* transmitter enable (IOX+13 bit 2) */

    /* Outputs */
    bool rxa;
    bool rsa;
    bool txa;
    bool tbmt;
    bool txu;

    /* Registers */
    uint8_t rxStatus;  /* HDLC_RXS_* */
    uint8_t txControl; /* IOX+7 byte, bit 7 forced 0 */
    uint8_t mode;      /* parameter control (IOX+1, INITIALIZE) */
    uint8_t sync;      /* sync/address (IOX+3, INITIALIZE) */
    uint8_t length;    /* character length (INITIALIZE, IOX+4 read clears) */

    HdlcSignalChanged onChange;
    void *context;
} HdlcSignals;

/**
 * @brief Set up a block: everything 0, and remember the change callback.
 * @param sig      The card's signal block.
 * @param on_change Called for every output change (RXA: for every write).
 * @param context  Passed back to on_change (the card's Device).
 */
void hdlc_signals_init(HdlcSignals *sig, HdlcSignalChanged on_change, void *context);

/**
 * @brief Card power-on / IOX+11 device clear: every pin and register to 0
 *        without reporting it, then TBMT rises (reported).
 * @param sig The card's signal block.
 */
void hdlc_signals_power_clear(HdlcSignals *sig);

/**
 * @brief The chip's reset input (DMA DEVICE CLEAR): registers and inputs to 0
 *        without an edge, TBMT to 1. RXA, RSA, TXA and TXU keep their state.
 * @param sig The card's signal block.
 */
void hdlc_signals_reset(HdlcSignals *sig);

/**
 * @brief Drive the receiver enable input. A 1->0 edge clears RSA and the
 *        end-of-message group of the receive status. RXA is not touched.
 * @param sig   The card's signal block.
 * @param value New level.
 */
void hdlc_signals_set_rxe(HdlcSignals *sig, bool value);

/**
 * @brief Drive the transmitter enable input; TXA follows it.
 * @param sig   The card's signal block.
 * @param value New level.
 */
void hdlc_signals_set_txe(HdlcSignals *sig, bool value);

/**
 * @brief Drive receiver active (RECEIVER START/CONTINUE: 1, list empty: 0).
 *        Reported on every call, not only on a change, because the DMA
 *        receiver also ORs bit 2 into the status by itself.
 * @param sig   The card's signal block.
 * @param value New level.
 */
void hdlc_signals_set_rxa(HdlcSignals *sig, bool value);

/**
 * @brief Load a new receive status byte. RSA rises when any bit other than
 *        RSOM goes 0->1.
 * @param sig    The card's signal block.
 * @param status New HDLC_RXS_* byte.
 */
void hdlc_signals_set_rx_status(HdlcSignals *sig, uint8_t status);

/**
 * @brief Read the receive status byte (IOX+2, DUMP DATA MODULE): returns it,
 *        then clears the end-of-message group and RSA.
 * @param sig The card's signal block.
 * @return The status byte as it was before the read.
 */
uint8_t hdlc_signals_read_rx_status(HdlcSignals *sig);

/**
 * @brief IOX+5 transmit data byte: TBMT drops. The byte goes nowhere.
 * @param sig The card's signal block.
 */
void hdlc_signals_write_tx_data(HdlcSignals *sig);

/**
 * @brief IOX+7 transmitter control byte: stored with bit 7 forced to 0;
 *        start of message clears underrun.
 * @param sig   The card's signal block.
 * @param value The byte written.
 */
void hdlc_signals_write_tx_control(HdlcSignals *sig, uint8_t value);

#endif /* HDLC_SIGNALS_H */
