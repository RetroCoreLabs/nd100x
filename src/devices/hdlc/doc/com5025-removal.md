# Taking the COM5025 chip out of the HDLC controller

The HDLC card is used by SINTRAN through DMA. Frame bytes go from memory to TCP
(byte-stuffed HDLC framing, `hdlc_frame.c`) and back, and never pass through the
COM5025 model. This page records what the chip model still does, so it can be
removed without changing anything SINTRAN sees. It is also the spec for the same
simplification in other emulators of this card.

Line numbers refer to the code as it was before the removal.

## What passes through the chip today

Nothing on the DMA data path:

- Transmit: IOX+17 TRANSMITTER START -> `dma_transmitter.c` reads the blocks ->
  `hdlc_frame_build_frame` (flag, CCITT checksum, stuffing) -> `modem_send_bytes`
  -> socket.
- Receive: socket -> `modem_tick` -> `hdlc_on_modem_received_data`
  (`device_hdlc.c:845`) -> ring buffer -> `hdlc_frame_add_byte` (CCITT check) ->
  `dma_receiver_process_complete_frame` writes the blocks -> status + level 13.

The chip's serial bit receiver reads a serial-input pin that nothing drives, so it
never delivers a byte. Its transmit checksum is computed but never sent
(`com5025_reg_calc_final_tx_crc` has no caller). `com5025_reg_is_next_byte_sync`
and `com5025_reg_set_callback` have no callers.

## What the chip still decides (must be kept, as card logic)

| Signal | Where it shows | Why it matters |
|---|---|---|
| Receiver active | receive status bit 2 | Gates reception: every TCP byte is dropped while it is 0 (`device_hdlc.c:858`). Set by RECEIVER START/CONTINUE, cleared by list empty (`dma_receiver.c:153,185`). |
| Status available | receive status bit 1, level 13 | Raised when a receive-status bit goes 0->1 (`chip_com5025.c:730`). Each received frame sets start + end of message (`dma_receiver.c:386`); end of message is cleared only by an IOX+2 read or the receiver enable falling, so this rises on the first frame after one of those. |
| Transmit buffer empty | transmit status bit 0, level 12 | 1 after reset and stays 1 in DMA mode ("transmitter idle"). Drops on an IOX+5 write. Level 12 check on IOX+11 writes. |
| Transmitter active | transmit status bit 2 | Follows the IOX+13 enable; feeds request-to-send -> clear-to-send -> "ready for sending" (bit 6) and a modem-change level 12. |
| Underrun | transmit status bit 1 | Never set true; always 0. |
| Receive status byte | IOX+2, and DUMP DATA MODULE low byte | Start/end of message after frames. |
| Mode, sync, length registers | IOX+1, +3, INITIALIZE | Stored only; read back by DUMP DATA MODULE (`dma_engine.c:564-572`). |

## Design: a high-level model of the chip's signals

The chip model is replaced by a small per-card block that models only the pins and
signals DMA traffic needs, at signal level, with no serial machinery:

| Signal | Kind | Set by | Cleared by |
|---|---|---|---|
| RXE (receiver enable) | input pin | IOX+11 enable bit, receiver DMA | IOX+11 |
| RXA (receiver active) | output | RECEIVER START / CONTINUE | list empty (an RXE 1->0 does NOT clear it in DMA use: measured, see below) |
| RSA (receiver status available) | output | a receive-status bit going 0->1 | receiver DMA on |
| Receive status byte (RSOM, REOM, ...) | register | each received frame | IOX+2 read, RXE 1->0 |
| TXE (transmitter enable) | input pin | IOX+13 | IOX+13 |
| TXA (transmitter active) | output | follows TXE | follows TXE |
| TBMT (transmit buffer empty) | output | reset | IOX+5 write |
| TXU (underrun) | output | never | start of message |
| Mode, sync, length | stored registers | IOX+1, +3, INITIALIZE | - |

Each output drives the same status bit and interrupt check it drives today, through
the same callbacks in `device_hdlc.c`, so the card logic does not change.

## Measured by the IOX test on the chip version

`tests/test_hdlc_iox.c` (297 checks) pins the behaviour before the removal. It found:

- Turning receiver enable off at IOX+11 does not clear receive bit 2: the chip drops only
  a pin that DMA reception never raised.
- Bit 4 (DMA module request) of IOX+10 and IOX+12 is cleared before the value is taken
  (`device_hdlc.c:320,340`), so SINTRAN never reads it as 1, although it gates level 12/13.
- SINTRAN writes IOX+11 = 000140 (device clear / maintenance + DTR) once and never 0, so the
  whole session runs in maintenance mode: RTS is forced and "ready for sending" stays set.
  Whether real hardware behaves this way is NOT VERIFIED.
- The IOX+11 device clear zeroes the stored modem flags and the modem does not report them
  again, so signal detect is missing from IOX+10 afterwards (034D has no SD).
- Transmitter active stays set after a DMA send: the transmitter clears its enable, not the
  chip's enable pin.
- DMA DEVICE CLEAR also clears the chip's mode, sync and transmit-control registers, so
  SINTRAN's IOX+3 and +7 writes before it are lost.
- SINTRAN reads DataAvail (receive bit 0) after each frame today; `dma_receiver.c:390-395`
  says it should not be set. Which is right is NOT VERIFIED.

These are pinned as they are; the removal keeps them. Changing any of them is a separate
decision.

## What can go

The serial bit shifter, bit stuffing, the bit receiver, the chip's own checksum and
checksum mode, character lengths, the sync match, the IO timers and clock call
(`device_hdlc.c:267-284`), the output pins and callbacks, and the shared static
register block (`chip_com5025.c:50`).

## Known effect: programmed I/O stops working

Character-at-a-time use of the chip (IOX+5 writes, IOX+0 reads in loopback) is what
SINTRAN's CONFIG-ROOL test and the TPE HDLC test program's PIO part use (commit
aa3964b). Without the chip that path no longer works; DMA must keep working. This is
the intended result of the removal, not a regression to fix.

## Defects found on the way

- The chip register block is one static variable shared by every HDLC card
  (`chip_com5025.c:50`): two cards share one mode, sync, status and transmit buffer,
  and resetting one clears the other. Removing the chip removes this defect.
- `dma_receiver.c:390-395` says "Do NOT include RTS_DATA_AVAILABLE" and the next
  line includes it. Which is right is NOT VERIFIED.
- IOX+4 is named "write character length" (`device_hdlc.h:42`) but handled as a
  read that writes 0 to the length register (`device_hdlc.c:310`).

## Not verified

- SINTRAN's own IOX order at setup: the driver source cited in comments
  (`MP-P2-HDLC-DRIV.NPL`, `SINTRAN-HDLC.TXT`) is not in the repositories searched.
- Whether SINTRAN depends on the once-per-arming status-available edge.
- What CONFIG-ROOL checks beyond transmit buffer empty and loopback.

## Test plan

1. An IOX-level test of `device_hdlc.c` (none exists today) that pins every status
   bit above, written and passing on the chip version first.
2. Remove the chip; the same test must pass unchanged.
3. Baseline on the chip version: boot SINTRAN with the HDLC card on, run HDLC
   traffic (SINTRAN's own HDLC use and XMSG over HDLC between two machines), and record every IOX to the card (address, value written, value read)
   and every level 12/13 raised. Repeat after the removal and compare the two
   recordings; any difference is explained or fixed before going on.
4. Two nd100x machines over HDLC TCP (`--hdlc=N:PORT` listens,
   `--hdlc=N:HOST:PORT` connects), SINTRAN traffic both ways.
5. nd100x against the RetroCore D100 over HDLC TCP.
6. TPE HDLC test program: DMA part passes, PIO part fails as stated above.
