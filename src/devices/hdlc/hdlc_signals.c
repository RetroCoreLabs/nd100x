/*
 * hdlc_signals.c - The few COM5025 pins and registers the HDLC card's DMA path uses, one block per card.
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
 */

#include "hdlc_signals.h"

#include <string.h>

/* Change an output and report it to the card, only when it really changes
 * (the old chip model reported pin changes the same way). */
static void set_output(HdlcSignals *sig, HdlcSignalOut signal, bool *pin, bool value)
{
    if (*pin == value)
    {
        return;
    }
    *pin = value;
    if (sig->onChange)
    {
        sig->onChange(sig->context, signal, value);
    }
}

void hdlc_signals_init(HdlcSignals *sig, HdlcSignalChanged on_change, void *context)
{
    if (!sig)
    {
        return;
    }
    memset(sig, 0, sizeof *sig);
    sig->onChange = on_change;
    sig->context = context;
}

void hdlc_signals_power_clear(HdlcSignals *sig)
{
    if (!sig)
    {
        return;
    }
    HdlcSignalChanged on_change = sig->onChange;
    void *context = sig->context;

    /* Silent: the card clears its own status registers at the same time. */
    memset(sig, 0, sizeof *sig);
    sig->onChange = on_change;
    sig->context = context;

    hdlc_signals_reset(sig);
}

void hdlc_signals_reset(HdlcSignals *sig)
{
    if (!sig)
    {
        return;
    }
    /* COM5025 reset: "clear all flags and status conditions, set TBMT = 1".
     * The inputs drop without an edge, so TXA stays as it was and an RXE
     * fall is not seen. */
    sig->rxStatus = 0;
    sig->txControl = 0;
    sig->mode = 0;
    sig->sync = 0;
    sig->length = 0;
    sig->rxe = false;
    sig->txe = false;
    set_output(sig, HDLC_SIG_TBMT, &sig->tbmt, true);
}

void hdlc_signals_set_rxe(HdlcSignals *sig, bool value)
{
    if (!sig)
    {
        return;
    }
    bool was = sig->rxe;
    sig->rxe = value;
    if (was && !value)
    {
        /* "A low level ... resets RDA, RSA and RXACT". RDA and RXACT are
         * never raised in DMA use (measured: receive bit 2 stays set). */
        set_output(sig, HDLC_SIG_RSA, &sig->rsa, false);
        sig->rxStatus = (uint8_t)(sig->rxStatus & ~HDLC_RXS_CLEARED_BY_READ);
    }
}

void hdlc_signals_set_txe(HdlcSignals *sig, bool value)
{
    if (!sig)
    {
        return;
    }
    sig->txe = value;
    set_output(sig, HDLC_SIG_TXA, &sig->txa, value);
}

void hdlc_signals_set_rxa(HdlcSignals *sig, bool value)
{
    if (!sig)
    {
        return;
    }
    sig->rxa = value;
    if (sig->onChange)
    {
        sig->onChange(sig->context, HDLC_SIG_RXA, value);
    }
}

void hdlc_signals_set_rx_status(HdlcSignals *sig, uint8_t status)
{
    if (!sig)
    {
        return;
    }
    uint8_t old_bits = (uint8_t)(sig->rxStatus & ~HDLC_RXS_RSOM);
    uint8_t new_bits = (uint8_t)(status & ~HDLC_RXS_RSOM);
    uint8_t rising = (uint8_t)(~old_bits & new_bits);

    sig->rxStatus = status;
    if (rising != 0)
    {
        set_output(sig, HDLC_SIG_RSA, &sig->rsa, true);
    }
}

uint8_t hdlc_signals_read_rx_status(HdlcSignals *sig)
{
    if (!sig)
    {
        return 0;
    }
    uint8_t value = sig->rxStatus;
    sig->rxStatus = (uint8_t)(sig->rxStatus & ~HDLC_RXS_CLEARED_BY_READ);
    set_output(sig, HDLC_SIG_RSA, &sig->rsa, false);
    return value;
}

void hdlc_signals_write_tx_data(HdlcSignals *sig)
{
    if (!sig)
    {
        return;
    }
    /* "TBMT = 0 on any write access to TDB". No transmitter takes the byte,
     * so TBMT stays 0 until a reset (programmed I/O is not emulated). */
    set_output(sig, HDLC_SIG_TBMT, &sig->tbmt, false);
}

void hdlc_signals_write_tx_control(HdlcSignals *sig, uint8_t value)
{
    if (!sig)
    {
        return;
    }
    /* Bit 7 (TERR) is read-only and never set, so it reads back 0. */
    sig->txControl = (uint8_t)(value & ~HDLC_TXC_TERR);
    if ((sig->txControl & HDLC_TXC_TSOM) != 0)
    {
        set_output(sig, HDLC_SIG_TXU, &sig->txu, false);
    }
}
