# The HDLC card without the COM5025 chip

The ND HDLC card has a COM5025 serial chip. SINTRAN III drives the card through DMA,
and in an emulator the frame bytes go from memory to TCP (byte-stuffed HDLC framing,
`hdlc_frame.c`) and back without ever passing through the chip. nd100x therefore
replaced its COM5025 model with a small model of only the chip signals that DMA traffic
needs. This page is the spec of that card: what was removed, what a card without the chip
must still answer, and how SINTRAN uses it, measured. It is written so other emulators of
this card (the LOKI NDDeviceCore HDLC core, RetroCore) can be made the same way.

All ND values are octal. Line numbers refer to the code after the removal unless a line
says otherwise.

## 1. How SINTRAN uses the card (measured)

Recorded with `--log=*:warn,hdlc:debug` from SINTRAN K (`BIGDISK0-K-100.IMG`, ND-100/CX)
with XMSG over HDLC TCP, card at IOX 1640 (offsets below are from 1640).

**Start-up**

| Step | IOX | Value | What it is |
|---|---|---|---|
| 1 | read +10 | 000140 | receiver transfer status: signal detect, data set ready |
| 2 | write +3 | 000020 | chip sync/address register |
| 3 | write +7 | 000020 | chip transmitter control |
| 4 | write +13 | 000020 | transmitter transfer control: DMA module interrupt enable |
| 5 | write +17 | 000020 | DMA command 0 = DEVICE CLEAR |
| 6 | write +7 | 000002 | chip transmitter control |
| 7 | write +11 | 000100 | receiver transfer control: DTR |
| 8 | write +11 | 000140 | DTR + device clear / maintenance |
| 9 | write +17 | 000140 | DEVICE CLEAR |
| 10 | write +11 | 000100 | DTR |
| 11 | write +15, +17 | address, 000400 | INITIALIZE; the parameter block holds mode, sync and length all 0 and a maximum receive block of 001160 |
| 12 | read +16 | 0 | |

**Receiver set-up:** write +11 = 000100, +15 = list address, +17 = 001000 (RECEIVER START,
list key 001000), read +16 = 0, write +11 = 001734 (receive enable, receive DMA, DMA module,
DTR, modem change, block end and frame end interrupt enables). That raises one level 13
("modem status change"); SINTRAN then reads +10 = 000144 (receiver active, signal detect, DSR).

**Each send:** write +11 = 001734, +15 = list address, +17 = 002004 (TRANSMITTER START,
bank 4), read +16 = 0, write +13 = 001134 (transmit enable, transmit DMA, DMA module, RTS,
frame end interrupt enable). The card marks the block sent (key 002403), raises level 12,
and SINTRAN reads +12 = 007505 (buffer empty, transmitter active, ready for sending,
block end, frame end, list end, finished).

**Each receive:** the frame lands in the next receive block (key 001403), level 13 is
raised, SINTRAN reads +10 = 001555 (data available, receiver active, flag received, signal
detect, DSR, block end, frame end) and writes +11 = 001734 again.

**Never touched by SINTRAN:** IOX +0, +1, +2, +4, +5, +6. In the chip registers SINTRAN
only writes +3 and +7 before a DEVICE CLEAR that resets them again.

## 2. What the card must answer

| Offset | Read / write | Behaviour |
|---|---|---|
| +0 | read | receive data: always 0 (only programmed-I/O reception ever filled it) |
| +1 | write | mode register, stored for DUMP DATA MODULE |
| +2 | read | receive status byte; clears end-of-message, abort, overrun and status available |
| +3 | write | sync/address register, stored for DUMP DATA MODULE |
| +4 | read | returns 0 and clears the stored length (the old code's quirk; a write does nothing) |
| +5 | write | transmit data: drops "transmit buffer empty"; nothing takes the byte |
| +6 | read | transmitter control byte as written at +7, bit 7 read as 0 |
| +7 | write | transmitter control; start of message clears underrun |
| +10 | read | receiver transfer status, then bits 8-14 cleared |
| +11 | write | receiver transfer control: device clear / maintenance, receive enable, DTR, interrupt checks |
| +12 | read | transmitter transfer status, then bits 8-14 cleared |
| +13 | write | transmitter transfer control: transmit enable, RTS, interrupt checks |
| +14 / +15 | read / write | DMA address |
| +16 / +17 | read / write | DMA command and bank bits (separate receive and transmit bank latches) |

## 3. The signal model

`hdlc_signals.h` / `hdlc_signals.c`, one `HdlcSignals` inside each card's `HDLCData`
(`device_hdlc.h:298`), so two cards share nothing. Each output change goes to
`hdlc_on_signal_changed` (`device_hdlc.c:1045`), which sets the status bit and runs the
interrupt check or request-to-send update the chip pin used to drive.

| Signal | Code | Rule |
|---|---|---|
| block | `hdlc_signals.h:69` | inputs, outputs, registers, change callback |
| output reporting | `hdlc_signals.c:31` `set_output` | an output is reported only when it changes |
| power-on / IOX+11 device clear | `hdlc_signals.c:55` | all 0 silently, then TBMT rises (reported) |
| DMA DEVICE CLEAR | `hdlc_signals.c:72` | registers and RXE/TXE to 0 with no edge, TBMT 1; RXA, RSA, TXA kept |
| RXE (receive enable) | `hdlc_signals.c:91` | 1->0 clears RSA and end-of-message/abort/overrun; RXA not touched |
| TXE -> TXA (transmitter active) | `hdlc_signals.c:108` | TXA follows TXE |
| RXA (receiver active) | `hdlc_signals.c:118` | RECEIVER START/CONTINUE 1, list empty 0; it gates reception: bytes from the line are dropped while it is 0 |
| receive status, RSA (status available) | `hdlc_signals.c:131` | RSA rises when a status bit other than start-of-message goes 0->1; each frame sets start + end of message, so RSA rises on the first frame after an IOX+2 read or an RXE fall |
| IOX+2 / DUMP read | `hdlc_signals.c:148` | returns the byte, clears end-of-message/abort/overrun and RSA |
| IOX+5 -> TBMT | `hdlc_signals.c:160` | TBMT drops; nothing raises it again until a reset |
| IOX+7 / IOX+6, underrun | `hdlc_signals.c:171` | stored with bit 7 = 0; start of message clears underrun, which is never set |
| mode, sync, length | fields `mode`, `sync`, `length` | IOX+1, IOX+3 and INITIALIZE write them; IOX+4 read clears length; DUMP DATA MODULE reads them |

## 4. Behaviour kept as it was (pinned by the IOX test)

`tests/test_hdlc_iox.c` was written and passing before the removal and still passes; it
pins these, which a port should copy or change only on purpose:

- Turning receive enable off at IOX+11 does not clear receive bit 2 (receiver active).
- Bit 4 (DMA module request) of IOX+10 and IOX+12 is cleared before the value is taken,
  so SINTRAN never reads it as 1, although it gates the level 12/13 interrupts.
- Maintenance mode is latched by the device-clear bit of IOX+11 and cleared only by an
  IOX+11 write of 0 (`device_hdlc.c:399-411`). SINTRAN writes 000140 at start-up and never
  0, so in nd100x the whole SINTRAN session runs in maintenance mode: RTS is forced and
  "ready for sending" stays set. Whether real hardware does this: NOT VERIFIED.
- The IOX+11 device clear resets the card but copies the modem's present line inputs
  (signal detect, DSR, ring indicator, ready for sending) back in, so signal detect stays
  in IOX+10 on a connected line (000144, 001555). Before BUGS.md H6 was fixed the clear
  zeroed them and the modem never reported signal detect again (000104, 001515).
- Transmitter active stays set after a DMA send: the transmitter clears its own enable,
  not TXE.
- DMA DEVICE CLEAR clears mode, sync and transmitter control, so SINTRAN's IOX+3 and +7
  writes before it do not survive.
- After each frame the DMA receiver sets data available (receive bit 0) and SINTRAN reads
  it; the comment at `dma_receiver.c` above that line says it should not. Which is right:
  NOT VERIFIED.

## 5. What was removed, and what stops working

Removed: `chip_com5025.c`, `chip_com5025.h`, `chip_com5025_registers.c`,
`chip_com5025_registers.h` (2116 lines) - the serial bit shifter, bit stuffing, the bit
receiver and receive queue, the chip checksum, character lengths, the IO timers, the
625-tick clock call in `hdlc_tick`, the pin arrays and callbacks, and the register block
that every card shared (`chip_com5025.c:50` before the removal). `src/devices/hdlc` went from
12371 to 10494 lines of `.c` and `.h` (8337 to 7102 of `.c` alone).

**Programmed I/O no longer works.** Nothing takes an IOX+5 byte or loops it back, so
"transmit buffer empty" stays 0 after the first byte and IOX+0 reads 0. Seven checks of the
IOX test that pinned the chip's programmed-I/O behaviour now pin this:

| Test | Before | After |
|---|---|---|
| iox5_tbmt | after 625 ticks IOX+12 = 000005 (chip took the byte) | 000004 |
| maintenance_loopback | IOX+0 = 0101 (looped back) | 0 |
| maintenance_loopback | IOX+12 = 000105 (byte taken) | 000104 |
| maintenance_loopback | IOX+0 = 0101 (second byte not yet taken) | 0 |
| maintenance_loopback | IOX+0 = 0176 (0x7E looped back) | 0 |
| maintenance_loopback | IOX+12 = 000105 (second byte taken) | 000104 |
| maintenance_loopback | out of maintenance IOX+12 = 000001 | 000000 |

**Fixed by the removal:** two cards used to share one chip register file (card 1's IOX+6
read card 2's IOX+7 value, a reset of one cleared the other). `hdlc_iox_two_cards` now
passes.

## 6. How it was checked

- **IOX test:** `tests/test_hdlc_iox.c`, 298 checks, ctest `hdlc_iox_tests` and
  `hdlc_iox_two_cards`. Its sequence tests replay the recorded SINTRAN order of section 1.
  Planted faults in the old and the new code were each caught (receive gate, status
  available edge, transmit buffer empty, transmitter active, bank latches, INITIALIZE
  write-back, DUMP layout, modem-change interrupt, IOX+6 after DEVICE CLEAR).
- **Full nd100x suite** on the new build: 138 of 138 ctest tests pass.
- **SINTRAN, two nd100x machines:** `tools/examples/hdlc_xmsg_two_systems.py` boots
  systems 100 and 101 (the second made with `ndtool --set-cpu 101`), starts the XMSG link,
  declares the direct route, and logs in from 100 to 101 with CONNECT-TO. Run with and
  without the chip: `RESULT: PASS` both times. `tools/examples/hdlc_compare_logs.py` on the
  two runs: no IOX value, interrupt or block status word in one run and not the other; the
  same 42 data frames each way, same bytes, same order. The only difference: machine A
  repeated its 4-byte link-start frame 89 times with the chip and 87 without, while B was
  still booting.
- **nd100x against RetroCore:** nd100x without the chip, as system 101, connected over HDLC
  TCP to a RetroCore ND-100 running SINTRAN K as system 100; the link started,
  `CONNECT-TO D100` answered `CONNECTION ESTABLISHED` and the remote banner and `ENTER`
  came back after ESC. No login was made on the remote machine.
- **TPE `HDLC-MEGALIN-D00`** (internal maintenance loop, ND-110CX):
  - `RUN DMA` prints DMA compare errors and loops, with and without the chip; the error
    lists are byte-identical. A defect from before the removal: BUGS.md H2.
  - `RUN PIO` with the chip: "No receiver interrupt"; without it: "No transmitter
    interrupt", as section 5 says. BUGS.md H3.

## 7. Not verified

- SINTRAN's driver source (`MP-P2-HDLC-DRIV.NPL`, `SINTRAN-HDLC.TXT`, named in code
  comments) was not found, so section 1 is what SINTRAN K did in these runs, not its full
  set of paths (error handling, link loss, other SINTRAN versions).
- Whether SINTRAN depends on status available rising only once per arming.
- What SINTRAN's CONFIG-ROOL test checks beyond transmit buffer empty and loopback.
- The marked items in section 4.
