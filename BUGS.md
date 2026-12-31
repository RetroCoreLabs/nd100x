
# Known defects



Each entry names a behaviour the emulator does not get right yet, the test or program that shows

it, and what is known about the real mechanism. An entry leaves this file when the mechanism is

emulated and the test that showed it passes.



## SMD controller (`src/devices/smd/device_smd.c`)



### S1. Overrun (status bit 11) can never happen



**Shows up as:** DISC-TEMA FUNCTION, test 5 "Status Register bits test", two errors, both marked

`7)` by the program:



```

Error after Read (overrun expected), Status Bit 13b remains 0 !        7)

   Status 041030b, Unit 0

Error after Write (overrun expected), Status Bit 13b remains 0 !        7)

   Status 041030b, Unit 0

```



(DISC-TEMA numbers status bits in octal, so its "Bit 13b" is the manual's bit 11, as its

"Bit 11b" for the parity item is bit 9.)



**What the hardware does:** ND-11.020.01 sec 5.4 (BIGFUNC) item 13: "Status bit 11 is checked by

doing read with the instructions IOX 0 three times in the waiting loop, and by doing write with the

instruction IOX 0 twice in the waiting loop." Status bit 11 is "FIFO over/underrun or ND-100 Bus

error" (sec 2.5, Read Status Register). The data goes through an 8 Kb FIFO between the disk and memory (sec 3, "Functional description",

and figures 10 and 11, FIFO timing). The CPU's I/O cycles in the wait loop keep the controller's DMA off the

bus long enough for the FIFO to overflow on a read or run dry on a write, while the disk keeps

turning.



DISC-TEMA's note 7 says overrun cannot be provoked "when the CPU and the controller have different

DMA channels, as in f.ex MPM-5 systems". Which of the two cases the emulated machine is has NOT

been checked.



**What nd100x does:** the whole DMA transfer is done at GO, in one go, and only the end of the

operation waits for the disk's real time. There is no FIFO and no bus between the CPU and the

controller, so nothing can fall behind.



**What fixing it takes:** move the DMA word by word at the disk's data rate through a FIFO the size

of the real one, with the bus taken by the CPU's I/O cycles. That needs the ND-100 bus cycle times

for IOX and for a DMA cycle, and the answer to the note 7 question for the machine nd100x emulates.



**Measured:** see `docs/DISC-FIFO-OVERRUN.md`. The DISC-TEMA item runs the controller in test mode

(control words 000014 and 004014, the card's own ring oscillator of about 15 MHz), and its loop does

20 IOX to device address 0, where nothing answers. On real hardware each of those holds the bus for

the 10-15 us IOX timeout. The fix also needs a CPU time per instruction, which no manual gives in

full; the document lists the figures that are known and where they come from.



**Decision:** left open. The fix needs a new time base in the CPU loop that all device timing would

depend on, and it changes nothing but this one diagnostic item. It stays red until that trade is

made differently.



### S2. Long mode: the ECC words may not match the real circuit



ECC control bit 2 ("Long", sec 2.8) makes a read deliver 516 words per sector: 512 data words, then

the 56-bit ECC and the 8-bit end-of-record byte. `smd_long_extra_words` divides the data field by

the polynomial G(X) of sec 3.4.1 as a plain 56-bit shift register, starting from zero (sec 2.8

bit 0: "reset to the zero initial state"). NOT verified: the order the bits go in (taken as each

word's bit 15 first), and whether the real network of Fig. 5 ("ECC Polynomials", three feed points

X1/X2/X3, data fed in differently on write and on read) leaves the same 56 bits as a plain division,

in the same order. DISC-TEMA FUNCTION only checks that the long read ends with data error (status bit 9), which

passes, so it says nothing about these four words. A program that reads them and checks them

(for example the ECC part of DISC-TEMA's other commands, or SINTRAN's error correction) may get

the wrong values.



### S3. Long mode: a write cannot keep the 4 extra words



A long write (M1 with ECC control bit 2) sends 516 words per sector. The image file holds data

fields only, so the 4 words after each 512 are dropped. A later long read of that sector gives the

ECC computed from the data, not the words that were written.



### S4. Address fields written by Write Format live in memory only



Write Format (M5) writes each sector's two-word address field. The image file holds data fields

only, so tracks formatted with fields other than the natural ones (cylinder, head << 8 | sector)

are kept in a table in memory (`SmdTrackFormat`, `disk_smd.h`). The table is lost when the emulator

stops. A real pack keeps its address fields. DISC-TEMA FUNCTION's address mismatch item passes

because it formats and reads back in the same run.



### S5. A write whose word count is not a whole number of sectors



Sec 2.8: "The Word Count is set to an integer multiple of the number of words in a sector when

device operation is M0-M3." What the drive writes after the last word of a shorter count is not

described. nd100x writes zero for the rest of the sector. Not checked against a real controller.



### S6. Control bit 1, "enable interrupt on errors", is never looked at



**Found by:** reading the code while porting it to NDDeviceCore. Not yet shown by a run.



**What the hardware does:** ND-11.020.01 sec 3.7, Fig. 14: "Error interrupt is enabled by

control word bit 1" - the line is (end of operation and bit 0) or (SB4 and bit 1).



**What nd100x does:** `smd_read_end`, `smd_timeout_end` and `finish_operation` raise the

interrupt only when bit 0 (`interruptEnabled`) is set. An illegal load sets b5 and b12 in

`smd_write` and raises no interrupt at all. The Winchester has the same gap (W11).



### S7. A compare mismatch stops the transfer and sets bit 12



**Found by:** code reading (NDDeviceCore port).



**Shows up as:** DISC-TEMA COMPARE, unit 0 against a copy on unit 1 with one word changed

(docs/DISC-TEMA-TESTING.md section 4.9). The word is found at the right track, but the report

has bit 12 and a second line the Winchester report of the same change does not have:



```

            Hardware Status: 052031b

            Controller finished

            Compare error

            Abnormal completion

            Additional Status: 100000b

            Controller not active after activate

```



Whether "Controller not active after activate" comes from this defect has not been established.



**What the hardware does:** ND-11.020.01, mode M3: "A mismatch causes compare error to be set".

Sec 3.7.2 and Fig. 14 list the abnormal ends as SB13, SB8 (when not formatting), SB7, SB6 and SB5.

A compare error is not one of them, so it should neither end the transfer nor set b12.



**What nd100x does:** `execute_go`, `DEVICE_OP_COMPARE_TRANSFER`: `handle_error(COMPARER_ERROR)`

sets b10 and b12 and `finish_operation` ends the transfer at the first differing word, leaving

the address and word counters on it. In test mode b9 is set as well.



### S8. A failed memory cycle never sets bit 11



**Found by:** code reading (NDDeviceCore port). Not yet shown by a run.



**What the hardware does:** ND-11.020.01 sec 2.5, status bit 11 "FIFO over/underrun or ND-100 Bus

error".



**What nd100x does:**

- **M0 and test M0:** the result of `dev_dma_write` is not checked. The word is lost, the

  counters step on, and nothing is reported.

- **M1:** a `dev_dma_read` below 0 runs `handle_error(READ_ERROR)` and `finish_operation`, and

  only b12 shows (see S11).

- **M3:** the failed cycle counts as a compare error (b10, b12).

- **M5:** the word is taken as 0 and the format goes on.



b11 is set in no mode.



### S9. The drive type chosen from the image size misses three drives



**Found by:** code reading (NDDeviceCore port). Not yet shown by a run.



**What the hardware does:** ND-11.020.01 sec 2.4: the cylinder table lists the Fujitsu 474 Mb

Eagle with 842 cylinders and the CDC 825 Mb XMD with 1024.



**What nd100x does:** `smd_disk_type_for_size` never picks the Eagle or the 515 MB drive. It picks

the XMD only for files of 0x33900000 bytes or more, which is larger than an XMD image (738,197,504

bytes). So an Eagle-sized image gets DT288 (19/18/823), and an XMD-sized image gets DT450 (24/26/711).



### S10. Operation codes 10-15 leave the controller active for ever



**Found by:** code reading (NDDeviceCore port). Not yet shown by a run.



**What nd100x does:** an activate with an operation code from 10 to 15 sets active and

nothing ever ends it. What the real card does with those codes is not in ND-11.020.01; a

controller that never answers again is unlikely to be it.



### S11. The status read throws away bit 13 set by an error



**Found by:** code reading (NDDeviceCore port). Not yet shown by a run.



**What nd100x does:** `handle_error` sets b13 in a copy of the status word, and the status read

then builds the word again without it. So read, write and bus errors show only b12, and a media

fault shows b12 where the drive should report "unit not ready" (b13).


### S12. A test mode write went to the disc image (fixed)

**Found by:** LOKI's SMD controller (NDDeviceCore) under DISC-TEMA, 2026-12-29.

FUNCTION test 5 gives a write in test mode with block address cylinder 52525B, sector 252B. `execute_go`
wrote the words at that place: a 78 MB image became a file of 2016672768 bytes. With an address that exists
the data there would have been lost. ND-11.020.01 chapter 4 runs test mode (step 3) before a drive is
connected (step 4), and calls the block address "a special pattern used only in test mode" (4.4.1), so no
disc is in it.

Fixed: a test mode write (M1) fetches and counts its words and does nothing with them; a test mode read
parity (M2) counts, and ends with data error (b9) like the test mode read. That the M2 ends with b9 is
taken from the read (same stream, no valid check bits); the manual does not name M2. Test: `smd_units`,
"a test mode write leaves the disc alone" and "does not make the image longer".

An image that DISC-TEMA has been run on with an older nd100x may be longer than it should be.

## Floppy DMA controller (`src/devices/floppy/device_floppy_dma.c`)

### F1. What still differs from the 3112 card's own program - OPEN

**Found by:** reading the card's Z80 ROM (34300G; hexadecimal addresses below are places in it) and running
ND's FLOPPY-STREAMER C03 from floppy 210523I01-XX-01D, FUNCTION, RUN, beside LOKI's floppy controller
(NDDeviceCore), 2026-12-29. PROVOKE-ERRORS says "Unable to provoke the error code" for 12, 13, 17 and 42 here;
with LOKI's controller in the same emulator (`nd100x_loki_discs`) it provokes all of them.

| Subject | The card | Here |
|---|---|---|
| Sector size or density other than the diskette's | error 12, the diskette's format in status 2 (0E9CH, 1E97H) | read as asked |
| Formats 3, 7, 12, 16 (octal) | error 13 (0A8DH) | accepted |
| Deleted records: write deleted, write EOF, find EOF | marked on the diskette; a plain read of one ends with error 17 (0EC1H) | acknowledged, nothing done |
| Format floppy, format track, copy floppy | done; filled with 40H, in single density E5H (12B4H, 12E9H) | acknowledged, nothing done |
| Identify (70 octal) | not in the command table (0AF9H): error 43 | OK |
| Sectors on a track | 26 of 128 bytes, 15 of 256, 8 of 512 in single density; 26, 15, 8 of 256, 512, 1024 in double (0B1BH) | 26 for all under 512 bytes |
| CRC error in a read | tried five times, the transfer goes on, error 5 at the end (0ED9H, 0BBEH) | stops |
| Check floppy, last address | the sector after the bad one (1455H) | the bad one |
| Status block, +10 and +11 | words that were not transferred (085EH, 0674H) | words transferred |
| DMA to memory that is not there | error 42 | not seen: `dev_dma_write` has no answer |

Deleted records and formats have no place in an image file; LOKI's controller keeps them in memory until the
diskette is changed.

## Winchester controller (`src/devices/winchester/device_winchester.c`)



The manual is ND-11.015.01 (Winchester controller, cards 3041/3038). Section numbers below are

from it.



### W1. Over/underrun (status bit 11) can never happen



Sec 2.2 and sec 4.2: the data goes through a 16-word FIFO between the drive and memory, and "If

the FIFO goes empty during write disk or full during read, status bit 11 will be set" (bit 11

is also the DMA channel error, sec 3.5). nd100x moves the whole DMA transfer at GO and

only delays the end of the operation, so the FIFO can never fall behind; bit 11 is set only when a

memory cycle fails. Same cause and same fix as S1: move the words at the drive's data rate through

a FIFO of the real size, with the bus taken by the CPU's own I/O cycles. Sec 5.6 names DISC-TEMA as

the checkout for this controller too; it has NOT been run against the Winchester yet, so whether

it tests overrun here is not known.



Measured cause and decision as in S1: see `docs/DISC-FIFO-OVERRUN.md`. Left open.



### W2. Address fields written by Write Format live in memory only



Write Format (M5) writes each sector's two-word address field (sec 3.4.6: word 0 bit 4 bad track

flag, bits 3-0 head; word 1 cylinder << 5 | sector). The image file holds data fields only, so

tracks formatted with other fields than the natural ones are kept in a table in memory

(`WDTrackFormat`, `disk_winchester.h`) and are lost when the emulator stops. Two more things are

not described in the manual and are guessed:



- sec 4.4 phase 5 writes "dummy data" into each formatted sector; what that data is is not said,

  so nd100x leaves the image's data fields as they were;

- a word count giving more fields than the track has sectors: nd100x uses the first track's worth.



### W3. Multi-sector transfers go on to the next head



A read or write of several sectors goes on to the next sector and, at the end of a track, to the

next head, the same order as the image file. The manual does not say whether the card does this.

The SINTRAN driver (WINCHESTER:NPL) splits transfers at the end of a track, so SINTRAN never

depends on it. A transfer that runs off the arm's cylinder ends in address mismatch, because the

card cannot step the arm itself (sec 2.2, sec 5.5).



### W4. The status bit for an operation on a drive that is not there



A unit with no pack is taken as a drive that is switched off: every operation, seeks and return to

zero included, ends with status bit 7 ("Disk fault or missing clocks", sec 3.5). The manual does

not name the bit a seek gives on an absent drive. Not checked on a real controller.



### W5. Stepping past either end of the disk



M4 (relative seek) stepping below cylinder 0 or above the last cylinder: the manual does not say

what the drive does. nd100x stops the arm at the end and reports no error.



### W6. A write whose word count is not a whole number of sectors



What the card writes after the last word of a count that ends inside a sector is not described.

nd100x writes zero for the rest of the sector, as S5 does for the SMD.



### W7. The block address register after an operation is inferred, not documented



nd100x moves the sector field of the block address register one past each sector the operation

dealt with, the failing one included, and a device clear leaves the register alone. This comes from

the SINTRAN driver, not from the manual: its error routine (WINCHESTER:NPL, IERR) gives a device

clear, reads the register (RDAD) and takes "register - 1" as the failing sector. What a real card

holds there after a good transfer, and whether the head or cylinder field ever moves, is not known.



### W8. Read Parity moves the memory address and word count, inferred



Sec 3.4.3: on M2 "No data transfer to the computer memory is performed." nd100x still runs the

memory address and the word count through the sectors, as if the words had gone to memory, and

ends with the address at start + word count and the count at 0. The manual does not say this.

The evidence is DISC-TEMA J02 PARITY-CHECK, the card's checkout (sec 5.6): it reads the

address back after every M2 and reports "Memory address Register not as expected" otherwise.

The SINTRAN driver makes the same check after every transfer it starts (WINCHESTER:NPL,

"MAR=OLDMAR+OLDWORDC ? >>> MEMER", "CORE ADDRESS REGISTER NOT AS EXPECTED"); whether it ever

starts an M2 has not been checked. Not checked on a real card.



### W9. Drive timing comes from the Micropolis 1320 series figures



Every operation keeps the controller active for the drive's time: seeks from the maker's

figures for the 1320 series (6 ms track-to-track, 28 ms average, 62 ms maximum, 3600 rpm), and

transfers for the wait until the first sector comes round plus one sector time per sector. Not

known, and so drawn as an assumption:



- the shape of the seek curve between the three seek figures (two straight lines, as for the SMD);

- whether the CDC Finch types (DISC-14MB, DISC-21MB) have the same figures; they get them;

- how long an operation takes that ends in an error found before any sector passes (empty unit,

  write protect, out of range): it ends after the old flat 10 ticks.



### W10. Status bit 12 on the 3038 (8 inch) card is not traced



**Shows up as:** nothing yet; no test or program has shown it.



**What the hardware does:** on the 3041 (ST506) bit 12 is the selected drive's Track 000 line,

and nd100x does that (`wd_read_status`). On the 3038, ND-11.015.01 sec 7.4 shows bit 12 coming

from an SB12 set/reset latch (11E, a 74LS279, reset by CE), and the signal that sets it is on

another sheet that has NOT been traced. Sec 3.5 calls the bit "0 (Not used)".



**What nd100x does:** bit 12 reads 0 on the 3038.



**What fixing it takes:** find SB12 on the 3038 sheets (sec 7.1-7.6).



### W11. Control bit 1, "enable interrupt on errors", is never looked at



**Found by:** code reading (NDDeviceCore port). Not yet shown by a run.



**What the hardware does:** ND-11.015.01 sec 3.4 lists control bit 1 as "Enable interrupt on

errors".



**What nd100x does:** `wd_transfer_end` raises the interrupt only when bit 0

(`interruptEnabled`) is set. Same gap as S6.



### W12. A failed memory write in M0 is not reported



**Found by:** code reading (NDDeviceCore port). Not yet shown by a run.



**What nd100x does:** the M0 loop writes to an address without memory and goes on as if the

word had been stored. Sec 3.5 bit 11 is the DMA channel error, so the card would report it. The

other modes test `dev_dma_read` for a value below 0, which never comes: with no memory there it

gives 0. The CPU does get its memory out of range interrupt. `dev_dma_memory_answers` (device.c)

tells if a cycle is answered; the SCSI card uses it, this card (and SMD, S8) not yet.



### W13. A control word without activate sets bit 3 while an operation runs



**Found by:** code reading (NDDeviceCore port). Not yet shown by a run.



**What nd100x does:** a non-activating control word sets "finished" (b3) even when the

controller is active, so the status can read active and finished at once. The ND-120 RTL

guards this case (`ND_WINCHESTER.v`, "ONLY WHEN IT REALLY IS IDLE").



### W14. The decoded cylinder and sector do not follow the block address advance



**Found by:** code reading (NDDeviceCore port). Not yet shown by a run.



**What nd100x does:** `wd_advance_block_address` (W7) moves the block address register, but

the cylinder and sector fields decoded from it are not updated, so a later use of them

reads the old address.



### W15. The Micropolis 1325 is sized at 1022 cylinders but given 1024



**Found by:** code reading (NDDeviceCore port). Not yet shown by a run.



**What nd100x does:** the 74 MB format (DT074) is 1022 cylinders in the SINTRAN layout table

(`disk_winchester.h`), but the drive entry has 1024, so the range check lets cylinders 1022

and 1023 through.


### W16. A device clear cannot stop data that has already moved



**Found by:** fixing the device clear (it now takes away the end of the cleared operation).

**What nd100x does:** all words and blocks of a transfer move at the activate; only the end is

timed. A device clear in the middle of a transfer therefore finds the whole transfer done in

memory and on the disc, where the real card (sec 3.4 bit 4) would have stopped part of the way.

Same cause as W1.



## SCSI controller (`src/devices/scsi/`)

Found by running the Norsk Data SCSI test programs from the TPE floppy 210523G02-XX-02D
(SCSI-TV-B00 and DISK-MM-B00, under TPE-MON-100-B00), on copies of `SCSI0.IMG` at SCSI IDs 0, 1
and 2. The manual is ND-210523G (Test Programs for ND-100/110/120), the SCSI-TV and DISK-MM
chapters. What passes: adapter tests 1 to 6; device tests 1 to 14 on ID 0, and 4 and 5 on ID 1
as well; DISK-MM SELECT-DEVICE, LIST-DISK-INFORMATION, LIST-REASSIGN-TABLE, LIST-REFRESH-TABLE,
VERIFY and FORMAT-INITIALIZE. SCSI-TV C04 (floppy 210523I01-XX-02D) passes device test 14 on ID 0;
it compares with VERIFY and BytChk there, where B00 reads the blocks back.

### C5. Mode pages and FORMAT UNIT: what still differs from the drive

**Found by:** DISK-MM FORMAT-INITIALIZE on a copy at ID 3, with `--scsi-debug`. It used to stop
with "(DF) Must be formatted", and after that was fixed with "(CS) Error in consistency of
partition block". Both are fixed (2026-10-31): the target now keeps current and saved values of
mode pages 1 to 4, takes MODE SELECT, keeps the current values as the saved ones on FORMAT UNIT,
loads the saved ones on reset, and answers MODE SENSE page 3Fh with the 1370's four pages in
ascending order. FORMAT-INITIALIZE ends with "-Ok- Directory size 125 Mb" and writes a partition
block with entry 7 at 129107, size 162 = (8 heads + 1) x 18 sectors per track. How DISK-MM checks
a format, with the trace addresses, is in the comments at `scsihdd_command_mode_sense` and
`SC_FORMAT_UNIT` in `scsi_hdd.c`, and in the NDInsight SCSI storage chapter. Tests:
`tests/test_scsi_hdd.c`, `test_mode_pages`.

**What is still not as the drive:**

- FORMAT UNIT keeps the current mode values as the saved ones. That the 1370 does this is
  inferred from DISK-MM's check; Micropolis document 110011 (SCSI implementation), which would say,
  has not been found.
- FORMAT UNIT does not touch the image. A real format leaves every block empty; here the old data
  stays. The defect descriptors after the 4-byte defect list header are not taken (an error is
  logged when the header says there are some).
- The saved values are kept in memory only, by choice: every run starts with the defaults. On a
  real drive they outlive power-off. Whether DISK-MM or SINTRAN looks at the saved values outside
  FORMAT-INITIALIZE has not been checked.
- MODE SELECT refuses nothing. The drive would refuse a field that cannot be changed set to a
  different value, and a skew larger than the sectors per track (Appendix B). The block descriptor
  is not taken: the block length stays at the image's 1024.
- Page 3 and page 4 default values follow the image, not Appendix B. Sectors per track, bytes per
  sector, cylinders and heads describe the image (18 x 1024, 898 cylinders, 8 heads), where the
  drive's defaults are 36 x 512 and 1024 cylinders. Tracks per zone is cylinders x heads (the drive:
  1), alternate sectors per zone 0 (1), alternate tracks per volume 0 (3 x data heads), interleave
  0 (1), cylinder skew 0 (12), and the HSEC bit in byte 20 is 0 (1). The original `SCSI0.IMG`
  partition block has entry 7 sized 171 = 9 x 19, which fits a drive formatted with 19 sectors per
  track, the Appendix A example; the image itself is 18 sectors per track.
- The mode data length (byte 0 of the MODE SENSE reply) counts itself, as the RetroCore C# sets
  it. What the 1370 sends there has not been checked against a document.

### C6. SCSI tape: what is not as the drive, and the CD-ROM target

The streamer exists since 2026-11-01: `--scsiN=tape:FILE` is a Tandberg TDC 3600 on a SIMH
`.tap` image (`src/devices/scsi/scsi_tape.c`, `tape_image.c`), built from the Tandberg TDC
3620/40/60 Reference Manual. Tests: `tests/test_scsi_tape.c`. On a blank tape at ID 1, both
SCSI-TV B00 (floppy 210523G02-XX-02D) and SCSI-TV C04 (floppy 210523I01-XX-02D) pass device tests
1, 2, 4, 5, 30, 31 and 32 with 0 errors (`RUN-DEVICE-TESTS ALL-TESTS`, 2026-11-01). C04 also
runs LIST-PRESENT-DEVICES (it shows "Seq Rem TANDBERG TDC 3600", block size 512),
PRINT-TAPE-STATISTICS, TAPE-SERVICES REWIND / UNLOAD / LOAD, DUMP-SENSE-DATA and CLEAR-DEVICE
without an error.

READ BUFFER and WRITE BUFFER are the standard SCSI commands (WRITE BUFFER 3Bh, READ BUFFER 3Ch,
T10 operation code list). The scanned Tandberg manual prints them the other way round. Until
2026-11-01 the target followed the manual: C04 device test 4 then failed, and B00 test 4 passed
without moving any data, because it read no buffer header and so wrote 0 bytes. With the standard
codes both versions move real data (C04 24 x 48 KB, B00 24 x 65531 bytes).

SCSI-TV device test 3 (Extended drive self test) sends SEND DIAGNOSTIC `1D 07 00 00 00 00`,
Selftest 2. Since 2026-11-01 the target answers GOOD with no operation and no tape motion, as
ND-210523G, "3.5 Known but not Corrected Errors", says the TDC 3600 does ("Device test 3 ...
executed on TANDBERG TDC 3600 will perform no operation"). Ronny chose that. C04 test 3 now ends
with no error. The Tandberg manual (9.3.18) calls Selftest 2 an acceptance test that writes and
reads the tape, without describing it. **Open:** what a real drive answers has not been measured.

Under SINTRAN L the streamer also does a full BACKUP-SYSTEM DEVICE-COPY of a 36945-page disk to
tape and back, both "- OK", and the restored disk is identical to the tape data (NDInsight
`SINTRAN/Devices/SCSI/SCSI-STORAGE-UNDER-SINTRAN.md` sections 9.0 and 10).

**Still red:**

- **COPY (18h) and linked commands** are refused with ILLEGAL REQUEST and an error in the log.
  Nothing on the ND side has been seen to send them.
- **Filemarks count as blocks** for READ POSITION / LOCATE block addresses. The manual does not
  say; it is marked as an assumption at `tape_image_block_address`.
- **Two Unit Attention assumptions** (comment in `tdc_command`): after power-on, reset or a new
  cartridge the tape is taken to be back at the start (the manual says "logically unloaded"), and
  a REQUEST SENSE as the first command returns the Unit Attention sense and clears it (the manual
  does not say).
- **Magtape is not there.** SCSI-TV device tests 20 to 23 are for the HP 88780 / NDSTK 2925
  magtape; `--scsiN=tape:` is always the streamer.

**CD-ROM:** `--scsiN=cdrom:FILE` is parsed but not implemented (`--help` says so). No ND CD-ROM
product has been found, and none of the SCSI-TV versions lists one.

### C7. The chip core keeps its data request through a reset

**Found by:** the DMA error test in `tests/test_scsi.c`: after a DMA run that was cut off, a master
clear and a SCSI bus reset, the next DMA run never moves a byte and gives no interrupt.

**What nd100x does:** `NCR_CommandChipReset` (`ncr5386.c`) does not turn the data request
(`m_dreq_state`) off, while the card's own copy (`dataRequestFromNCR`) is cleared. The request is
reported on a change only, so the next one is never seen. It needs a request that is left standing
at the reset, which is what a DMA error on a transfer out of memory leaves.

**Why it is open:** `ncr5386.c` is on the list of files that are not edited in this repository. The
fix belongs there: `NCR_SetDreq(ncr, false)` in `NCR_CommandChipReset`.

### C8. Sense data of the disc: what is still not as the standard

**Found by:** code reading (SCSI-2 X3T9.2 section 8.2.14).

- Sense data stays after REQUEST SENSE has given it. The standard clears it on the next command, so
  a second REQUEST SENSE should answer NO SENSE.
- A disc ID with no image gives sense bytes that are all 0, and TEST UNIT READY there ends with CHECK
  CONDITION without setting NOT READY.
- SEEK (6) past the last block puts the sense key in byte 0 and answers CONDITION MET.
- READ (6) and READ (10) of a block that is past the end or cannot be read both answer ILLEGAL
  REQUEST 24h (invalid field in CDB) without a block number; only VERIFY and REASSIGN BLOCKS tell
  the two apart and give the number in bytes 3 to 6.

### C9. The bus error of a DMA cycle: two details not proven

- Where the memory address register stands after a cycle that nobody answered. nd100x leaves it at
  the failing word; the address clock on drawing 350007 sheet 23 was not followed to the end.
- PES bit 14 (DMA) is not set for a memory out of range that came from a DMA cycle
  (ND-06.016.01 sec V.5 says it is). It goes for every DMA card (`mms_handle_memory_out_of_range`).

## Terminal (`src/devices/terminal/device_terminal.c`)

### T1. Typed keys reached SINTRAN about ten times faster than a real line carries them (input fixed)

**Found by:** `tools/installs/backup-manager-b02/install.py`, 2026-11-04. The line
`COPY-FILE "(SYSTEM)UE-ERMSG-EN-D05:ERR",(211075C03-EN-01D:FLOPPY-USER)UE-ERMSG-EN-D05:ERR`
(89 characters, sent through `--pipe` in one write, 0.1 s after the `@` that followed
ENTER-DIRECTORY of a floppy) arrived as `...FLOPPY-USER)UESG-EN-D05:ERR`: characters 71-74
(`-ERM`) were gone, and SINTRAN answered NO SUCH FILE NAME.

**Not every time:** the same steps repeated eight times on a copy of the same pack lost
nothing, and lines of up to 120 characters typed at a quiet `@` arrived whole.

**What is known:**

- nd100x does not lose them. Its key queue holds 256 keys and was not full, and the only other
  way a key is dropped, a device clear, loses at most one key, not four in a row.
- SINTRAN does. The terminal input data field DTxxR has a ring buffer of capacity "40 + 40"
  (ND-60.112.01 Appendix A, DTxxR, MAX), 64 characters if that is octal as the listing
  values are (assumed, not checked against the running system). A key that arrives while the
  buffer is full is lost. Losing keys 71-74 fits that: 64 in the buffer plus the few the command
  reader had already taken.
- nd100x hands the next key to the CPU about every 100 instructions once the last one was
  read and output is idle (`terminal_tick`, `MAX_TICKS` = 100). A 9600-baud line carries one
  character per 1.04 ms. So the 89 keys arrive in a small part of the time a real line would
  take, and a command reader that is busy for a moment falls behind where on a real line it
  would not.

**Input fixed 2026-11-04.** A key now reaches the UART when its line time has passed: start
bit, data bits, parity bit and stop bits as the input control word sets them (IOX 303 bits
11-14, ND-06.016.01 B.1), at the line speed, in instructions at the emulator's real-time rate
(`cpu_throttle_get_mhz`, 0.5275 MHz unless `--throttle` sets it, the rate the 20 ms clock is
built on). 8 data bits and 2 stop bits at 9600 baud are 604 instructions. The line speed is
`[terminals] baud` (default 9600, speed switch setting 7; ND-06.016.01 Appendix C.1.2 for the
console, C.2.3 for the 3010 terminal module). The keyboard / `--pipe` reader and the telnet
reader take no more keys than the queue has room for, so a long paste waits at its source and
is not dropped. Tests: `devmgr_tick_tests` (line times for 8N2, 7E1, 5 bits with 1.5 stop bits
and 19200 baud; a 300-key burst arrives whole and in order), `machine_config_tests`. On the
machine: single lines of 40, 89 and 120 characters and three pastes of 426 characters in one
write each reached SINTRAN whole.

**Input no longer waits for output, 2026-11-08.** A key used to wait until the output channel
was idle as well, a condition from the first commit that no manual gives. The card has two
independent channels ("Each channel is controlled independently and contains its own set of
control, status and data registers", ND-06.016.01, Example 2: Terminal Interface), and input
status bit 3 is held back only while MOPC is active (B.1, IOX 302). Test: `devmgr_tick_tests`
writes a screen character 10 instructions before a key's line time ends; the key arrives
after exactly its line time while the output channel is still busy (this check fails with the
old condition). On the machine, old and new code gave the same result: `LIST-FILES ,TERMINAL`
plus eight 16-letter words in one write. SINTRAN took the first 72 typed-ahead characters
(four words and `ELSZ`) and dropped the rest, the same on both. That is SINTRAN's own
typeahead limit while a command prints, not the emulator.

**The browser build no longer loses keys past 256, 2026-11-09.** It got every key of a paste
or a WebSocket frame pushed in at once, and the queue dropped all past its 256. Keys that find
the queue full now wait in a backlog (`src/devices/terminal/terminal_backlog.c`) that
`SendKeyToTerminal` fills and `Step()` empties as the queue has room. Test:
`terminal_backlog_tests` (3000 keys pushed at once, drained every 10000 instructions as the
browser worker steps, all arrive in order with the overrun bit clear; the ring grows while it
has wrapped). The browser build compiles; it was not run in a browser.

**Output stays at full speed, by choice (Ronny, 2026-11-08).** About 100 instructions a
character (`IODELAY_TERMINAL`), about six times faster than a 9600-baud line. It is not to be
slowed to the line speed.

**Still not as the hardware:**
- **IOX +1, "data rate selection"**, on the terminals of the 3010 module is still a no
  operation: ND-06.016.01 (B.2) names the register but gives no bit layout, so a program that
  sets a line speed this way is not followed. On the console (IOX 301) it is a no operation on
  the real card too (B.1). SINTRAN's `TSPEED` (DTxxR) was not traced.
- Input status bit 3 is not held back while MOPC is active (B.1, IOX 302); nd100x does not
  model that.

### T2. The terminal card throws away every 0 byte a program writes, before it traces it - OPEN

**Where:** `src/devices/terminal/device_terminal.c`, `case TERMINAL_WRITE_DATA`: `if (value == 0) break;`
comes before `terminal_input_trace('W', ...)` and before the byte goes to the screen. It has been there since
the first commit (47dee77, 2025-04-20) with no comment, manual or measurement behind it (`git log -S`).

**Why it matters:**
- A program that writes 0 on purpose loses it. BACKGAMMON (NO-GA) sends `DLE 05 NUL ESC # 6` before each board
  line; a TDV takes the two bytes after DLE as the cursor position, so without the NUL it takes `05 ESC` and shows
  `#6` as text (sintranx m8, the application lane's `~/app-keep/sys-use9-m8`; sintranx has a drop of its own,
  `run/run.c io_write_char`).
- sintranx 430e82b took "SINTRAN III sends no 0 to the console card" from an `ND100X_INPUT_TRACE` run on nd100x.
  That trace could never show a 0, because of this drop, so it measured nd100x, not SINTRAN.
- SINTRAN's own output path (version L source: TRTPUT, RBPUT, the level-10 driver) tests no byte value (silent
  lane, NDInsight `tools/sintran-segment-carver/versions/L-VSX-500/re/mon-analysis/2B-OutByte/ZERO-BYTE-OUTPUT.md`;
  read, not run). What the real card does with a 0 is not found in ND-06.016.01 yet: NOT VALIDATED.

**Settled by:** boot 8b's breakpoint on OUTBT (032355) with A=0 (MON lane low), then the card change and the
sintranx change together, each with a test that fails first.

## Interrupt system

### I3. `run_end_tests` failed once, cause unknown

Seen once, in a full ctest at `-j4` on 4bdcf3f (2026-12-02); which check failed was not kept. Not seen again: 200 runs
one at a time, 4 full ctests, 1,200 runs 24 at a time, and ThreadSanitizer reports nothing in it. On 2026-12-03 (at
0324f1e): 400 runs 16 at a time while two full ctests with AddressSanitizer ran beside them, and 15 full ctests at
`-j4`, all passed. strace of one run: every file it writes is under its own `mkdtemp` folder, so no file is shared with
another test. Not ruled out: the run library's machine has the wall clock on (`rtc_wall`), and the test has two
10-second `alarm` limits (memory faults, FIFO). If it fails again, keep its output
(`Testing/Temporary/LastTest.log`) before another ctest.

### I2. TPE-MON B01 stops with "TPE42 The clock does not work" on a fast host (nd-lang BUGS.md P27)

`nd120_tpe_pipe` and every boot of the TPE floppy on the default clock. **Cause, measured 2026-12-02:**
TPE starts the clock (IOX 13 with 20001B), works, and 152,001 instructions later reads its count of clock
pulses once (`LDD I` at 056347B, `SKP` pair at 030566B): 0 is the fatal error. The default clock
(`--rtc=wall`) gives a pulse every 20 ms of host time, whatever the speed of the CPU; the CPU is not
held to the speed of an ND-100. At 18.7 million instructions a second the 152,001 take 8 ms, so whether
a pulse falls among them depends on the phase. On a real machine (0.5275 MIPS) they take 288 ms.

Not new: the binary of 16 November fails the same way (10 of 80 runs, 4 at a time; 1,172,996 instructions, as in
the failing runs of 2 December). With that binary: `--rtc=ticks` 0 of 16, `--throttle` 0 of 16 failed.

The same cause, at INSTRUCTION-C03 (ND-110/CX): `** ERROR **: NO CLOCK INTERRUPT DURING CPU-CYCLE MEASUREMENT` in the
header, 2 of 3 runs on the default clock, `--rtc=ticks` 0 of 2, `--throttle` 0 of 1 (2026-12-02). `tools/tpe_autorun.py`
reported it as PASS until then; it reports it as FAIL. No ctest or CI job runs that script.

Not fixed: the CPU speed and the clock agree only with `--rtc=ticks` or `--throttle`; wall clock and full speed
together were chosen as the default (e3e93ee). Open: which of them a stand-alone program should get.

Owner's decision, 2026-12-03: programs run at full speed; the throttle is the "original speed" option
(`--original-speed`, the same as `-Z` / `--throttle`); a program's clock counts from instructions at the speed
setting, not from the PC's clock. Done: the instruction clock (`--rtc=ticks`) now pulses every 20 ms of instructions
at the speed setting (`cpu_throttle_get_mhz`, 10550 at 0.5275 MHz), not at a constant of its own (test_rtc).
Measured at INSTRUCTION-C03, ND-110/CX, 2026-12-03: the wall clock failed 3 of 3 runs (`NO CLOCK INTERRUPT DURING
CPU-CYCLE MEASUREMENT`), `--rtc=ticks` passed 3 of 3 (`tools/tpe_autorun.py --nd100x-arg=--rtc=ticks`).
Still open: the default clock of a booted machine is the wall clock. A TPE floppy and a SINTRAN disc boot the same
way, and nd100x cannot tell a stand-alone program from SINTRAN; with the instruction clock at full speed SINTRAN's
own clock runs as many times too fast as the CPU does. Which clock a booted machine gets by default is the owner's to
decide.

Owner's decision, 2026-12-10: the default clock stays the wall clock at full speed. The TPE test
(`nd120_tpe_pipe`, the only ctest that boots TPE or a stand-alone test floppy) passes `--rtc=ticks`
(`tools/examples/tpe_instruction_nd120.py`); 12 of 12 runs passed with it (Debug, `HOUSE_WERROR=ON`). A TPE floppy
booted by hand uses the same setting: `--rtc=ticks` or `[machine] rtc = ticks` (docs/TPE-AUTORUN.md, "The clock
setting for a TPE floppy"). Still open for a hand boot of a TPE floppy without that setting: it can stop with TPE42.

### I4. `mfbus_bridge_tests` failed once, cause unknown

Seen once, in a full ctest at `-j6` on 2026-12-03 (working tree on 56f0dcf with the clock change of I2); which check
failed was not kept. The test does not build the clock card in (`tests/CMakeLists.txt`, `test_mfbus_bridge`) and
waits on threads with `usleep`. Not seen again: 21 runs alone and 10 full ctests at `-j6`. If it fails again, keep
`Testing/Temporary/LastTest.log` before another ctest.

## Program loader (`src/ndmon/nd100_run.c`, `src/ndlib/load_prog.c`)

### P1. A :PROG shorter than its header, and an empty :BPUN, give answers SINTRAN's were not compared with - OPEN

An empty :PROG gives SINTRAN III's NO SUCH PAGE (error 22B), as lane 2 does (MON lane low boot 8b,
2026-12-25: CREATE-FILE ZQEMPTY:PROG,0, then ZQEMPTY at @, printed NO SUCH PAGE and @ again;
`run_end_tests` empty_prog). Two neighbours were not measured and keep nd100x's own texts:

- a :PROG of 1 to 511 bytes (shorter than its 512-byte header): `Could not load the :PROG file -
  not running.` (load_prog.c only logs "header too short"; what it adds to that text was not run);
- an empty :BPUN: `Cannot open the program file: the file is empty, or the host gave no size`.

Settled by: the two cases on lane 2, then the same change test first.

## Command line (`src/frontend/nd100x/nd100x.c`)

### L1. With `--config`, a `--scsiN` given on the command line is dropped without a word (fixed)

**Fixed 2026-11-08.** `--show-config`, `--write-config` and a `--config` boot now resolve the
machine through one function, `resolve_machine_config()`: the INI, then
`apply_cli_to_machine_config()` on top, then the check. The command-line HDLC loop runs only
without `--config`, since with it the lines are in the machine config already. Test
`cli_over_ini_unit` (`tests/test_cli_over_ini.py`) boots the built nd100x with `--config` and
checks that `--scsi1=tape:` attaches the drive, `--cputype` sets the CPU, an HDLC line is
added once, and without the flags the INI's values stand. Run on the old `nd100x.c`, the
tape and CPU type tests failed and the other three of the five then written passed (the HDLC
test was added after). So `--cputype` next to `--config` was dropped as well.
What follows is the record of the defect.

**Measured 2026-11-08:** `nd100x --pipe --config=machine.ini --scsi1=tape:tape.img`, where the
INI has `[controller.scsi.0] enabled = yes` and no `disk1`. SINTRAN selects SCSI ID 1 for
`@DEVICE-FUNCTION STREAMER-1` and the selection times out every time (`SCSI/NCR: selection:
timed out` in the `--scsi-debug` log); the log has no "unit 1 attached as tape" line and SINTRAN
answers `NO RESPONSE FROM DEVICE`. With `disk1 = tape:tape.img` in the INI instead, the drive
is attached and REWIND / LOAD work.

**Why, from reading the code (not traced):** `apply_cli_to_machine_config()`, whose comment
says "CLI wins over the INI", is only called on the `--show-config` / `--write-config` path
(about line 1267). The `--config` path that builds the machine (about line 1300) loads the INI
and never calls it, so every flag that function copies is left out on a real run - `--scsiN`
measured; `--smdN`, `--wdN`, `--cputype`, `--fpp` and the others it handles not tried. No
message says a flag was ignored.

**Affects:** `tools/nd100x_expect.py` passes `scsi={...}` as `--scsiN`, and
`docs/pipe-automation.md` shows `config=` together with `scsi=`; that combination does not
attach the drive. Workaround used: none in the repo; the Backup Manager check runs of
2026-11-08 wrote the tape into the INI.

### L2. A BPUN given with `--image` (or as a floppy) starts at the Boot field, not the Start field

**Found by:** the hand-over of 2026-07-26 on the shell's program loader (deleted 2026-12-12,
this entry keeps the point); checked again in the code 2026-12-12. Not run.

**What the code does:** `bpun_load()` (`src/ndlib/load_bpun.c`) returns `bpun.boot`, and the
`BOOT_BPUN` and `BOOT_FLOPPY` cases of `src/machine/machine.c` set `g_start_addr` to it. The
BPUN format (`docs/BPUN-FILE-FORMAT.md`, "Loader rules") says the entry point is the Start
field; Boot is the address of the old bootstrap loader, often 0, and Action decides whether
the program starts (0) or stops in OPCOM with P = Start. The shell's `RUN-PROGRAM` path already
uses the Start field and Action through `GetLastBPUNHeader()`. The comment above the
`return` in `load_bpun.c` calls `bpun.boot` "the program's start address", which the format
document contradicts.

**Not known:** whether any image booted this way has Boot different from Start (if they are
equal for every BPUN used so far, nothing has shown it). A test that loads a BPUN with
Boot 0 and Start non-zero through `--image` would show it.

## ND product installers (`tools/installs/`)

### P1. Backup Manager B02 reinstall: "Filename syntax error" joining BM-OPERATOR

**Found by:** running ND's Backup Manager installer `(211226B02-XX-01D:FLOPPY-USER)IN-BCKMAN-XX-B02:PROG`
a second and a third time on a pack where it was already installed, answering N to
"delete previous version" and "delete current version", 2026-11-02.

**Shows up as:** on floppy 211226B02-XX-04D, after the box "Add the file
(211226B02-XX-04D:FLOPPY-USER)BM-OPERATOR-B02:DO02 to the file (BACKUP-MANAGER)BM-OPERATOR-B02:DOM.":

```
Filename syntax error
1.1594 ^FILE_COPY HE_BUF,SPE_TO_FILE_1
```

The installer goes on and ends "INSTALLATION - FINISHED". The first run on the same pack, with
no Backup Manager on it yet, printed the same box and no error.

**What is known:** the join is the routine `SPE_COPY` in the installer program
`IN-BCKMAN-XX-B02:PROG`: `HE_BUF` is the full name of the floppy file, `SPE_TO_FILE_1` is
`BM-OPERATOR-B02:DOM` (from `IN-BCKMAN-XX-B02:INIT`). Another routine, `COP_SPE_SET`, changes the
type of a target that already exists to `:NEW`, which is the only path that differs on a
reinstall. Not traced: the value of `SPE_TO_FILE_1` when `^FILE_COPY` runs, and which
SINTRAN call returns the error. So it is not known yet whether this is the installer itself
(it would fail the same on a real ND-500) or something nd100x does differently.
`tools/installs/backup-manager-b02/install.py` installs on a pack without the Backup
Manager, which does not take this path, and stops if "Filename syntax error" appears.

### P2. Backup Manager B02 file copy to and from the streamer: what is still open

**State 2026-11-04: backup and restore of several files, and List-volume, work.** A COPY of four
files of user RONNY to `BMTEST-1` and back onto a pack where they were deleted gave four
byte-identical files. Services / Tape-operations / List-volume lists the volume, but only with
terminal type 6 (VT100); on terminal type 2 the command `LIST-VOLUME` does it (see the
036602B point below).

**State 2026-11-03: single-file backup AND restore on `STREAMER-1` work.** Measured on copies
of a pack made by the `tools/installs/` chain (BACKUP-SYSTEM I05, ND-500 monitor J04,
LINKAGE-LOADER H02, LINKER B01, Backup Manager B02), machine `ND120CX` with `fpp = 32`:

- Backup: BM-OPERATOR `COPY` of `(PACK-ONE:RONNY)TEST:SYMB` to volume `BMTEST-1` on
  `STREAMER-1` unit 0, mode OV -> "File(s) copied: 1". The tape holds a Backup Manager volume
  (`MEDH` header, `BMTEST-1`, `PACK-ONE`, `RONNY`) and the start, middle and end of the
  5340-byte file.
- Restore: a fresh copy of the pack with `(RONNY)TEST:SYMB` deleted (`ndtool --rm`), the same
  tape, `COPY` from `VOLUME BMTEST-1 STREAMER-1 0` to `DIRECTORY PACK-ONE RONNY`, `INCLUDE
  TEST:SYMB` -> "File(s) copied: 1"; the restored file is byte-identical to the original
  (`cmp`) and keeps its date 1998-09-22 22:04:39.

The earlier "No files copied" was the set-up, not the emulator. What the working runs did, in
this order (2, 3 and 5 each found by a run that failed without it; 1 by earlier runs; 4 replaced
the name *XM-FIDO and was not tried without since):

1. XMSG (`START-XMSG` in SINTRAN-SERVICE-PROGRAM), then `@START-SERVERS`, then the ND-5000
   (ND-895061-1A, the LOAD-MODE step). In another order the swapper takes the multiport memory
   and the NUCLEUS servers find no room for their LAMUs.
2. `@DEFINE-MASS-STORAGE-UNIT STREAMER-1 0`. With the "Computer name" field blank, B02 looks a
   device up ONLY in SINTRAN's directory and device-name tables (MON 244B GetDirEntry for
   entries 0-45, MON 245B GetNameEntry) - routine `GetS3Device`, 0x10070D39 in
   BM-OPERATOR-B02:DOM. Without the mass-storage unit it finds nothing and prints error 33575
   `D100.STREAMER-1,0`. The peripheral file `(SYSTEM)STREAMER-1` (2226B) is needed as well, for
   `@DEVICE-FUNCTION`.
3. `DOMINO-MODE = OFF` in `(ND-OPERATIONS)BM-PARAMETER-B02:DATA` (ND's own switch, "Search for
   DOMINO sequential devices"). With ON, every COPY opens the DOMINO name server
   `DP-NAME-SERVER` through NUCLEUS; on a machine without DOMINO that answers 101012B
   `nke_NAMENOTFOUND` (correct: nothing registers the name), and B02 accepts only 101014B there
   (0x100760D7-0x100760E8), so the COPY ends.
4. A local system name in XMSG: `@XMSG-COMMAND`, `DEFINE-REMOTE-NAME,,D100,100`, `EXIT`. Backup
   Manager asks XMSG for it (XROUT XSGNI) and puts it in front of every directory name
   (`D100.PACK-ONE`); without one it got `*XM-FIDO`. XMSG forgets it when XMSG is stopped.
5. Leave the "Computer name" fields EMPTY for local devices. With `D100` typed, B02 takes its
   tape path, opens `D100.STREAMER-1'` through MON 50B, and SINTRAN answers 260B
   "File-access reentrant segments are not loaded": remote file access (COSMOS FAU), which this
   pack does not have.

`@RT DMASRV` was typed before BM-OPERATOR in the measured runs; whether a file copy needs it was
not tried. The run scripts (`nuc4.py`, `run5.sh` backup, `run6.sh` restore) are probes outside
the repository; a `tools/installs`-style script is not written yet.

**Still open:**

- **Error 33504 (octal) during the restore**, printed after the file list and before
  "File(s) copied: 1". Traced 2026-11-03; it is **Backup Manager's own "reached blank tape"
  report, not an emulator fault**:
  - The restore's tape traffic (`--scsi-debug`, MON 144B logged): READ 2 blocks `MEDH`, READ 2
    `VOLH`, READ 2 the `OBJH` header, READ 12 the file's data (blocks 6-17), then READ 12 ->
    filemark at once (residue 12), READ 2 -> the second filemark (residue 2), READ 2 -> BLANK
    CHECK. SINTRAN answers those three reads 3B, 3B and 143B. The tape (SIMH walk) holds exactly
    what the backup wrote: those records, two tape marks, nothing more. The drive answers are
    the ones the SCSI sequential-access rules and the TDC 3600 manual give (`scsi_tape.c`).
  - BM-OPERATOR turns the read status into its own code at 0x100636C9: 3B -> 33505, 143B ->
    33504 when bit 10 of the device's flag bits is set, 100B/146B -> 33503. It stores the code
    in its status word (data 0x08012DFA). The tape routine 0x1000E2C3 sees 33504 there
    (0x1000E762), sets its error flag, and the status-line routine 0x1001CC14 prints 33504
    instead of its progress text; then "Rewinding".
  - So with `INCLUDE`, BM goes on searching for more matching files after the volume, reads
    past both tape marks into blank tape, and reports that. The text is missing because
    `UE-ERMSG-EN-D06` has no texts for BM's 337xx codes. `REEL-END` is not a missing trailer:
    it belongs to `HandleEOT`, the end-of-tape handling for a backup over several tapes.
  - Not verified: that a real machine prints the same line. The same SINTRAN status would come
    back from a real drive at the end of recorded data, so it is expected to.
- **036602B and BM-OPERATOR exits** when Services / Tape-operations is chosen on terminal
  type 2 (Teletype ASR 33), measured 2026-11-04. On type 6 (VT100) the same menu works. The
  same number appeared on VT100 when EXIT was typed into a form field, without the exit.
  036602B is "Invalid parameter value given": group 366B "Backup Manager -
  Operator/Definition", message 2, in `UE-ERMSG-EN-D05:ERR` (a code is group x 64 + message;
  the file layout is in NDInsight's SCSI storage document, 10.3.6a; read 2026-11-07). The
  earlier "not in D05" was a text search for the number, which the file does not hold. So
  the program refused the menu word. Not an emulator fault (2026-11-08): on terminal type 2
  the `BmOp:` prompt takes the batch command words in the `BATCH-COMMANDS` table of
  `BM-OPERAT-EN-B02:DATA` (BACKUP-START, COPY, LIST-VOLUME, ERASE-TAPE, SET-TAPE-DENSITY,
  plus EXIT), not the menu words. Measured: `LIST-VOLUME` lists the tape, `SERVICES` after it
  gives 036602B and the exit, and the User Guide's name `LIST-VOLUME-ALL-OBJECTS` gives
  036602B too. The code that reads the table was not traced, and why the program ends after
  the error is not known.
- **`@RT DMASRV` is not needed; `DEFINE-REMOTE-NAME` is needed for a backup** (step 4),
  measured 2026-11-08 on a pack fresh from the five install scripts. Without the name the
  backup stops with `000021B: Illegal character in parameter` / `*XM-FIDO`, "No files
  copied". With the name and no DMASRV: "File(s) copied: 3", and a restore onto a copy with
  the files deleted brought all three back byte for byte, with and without the name.
- **A second COPY in the same BM-OPERATOR run** after a FAILED one took "COPY" and every answer
  after it as new commands (measured 2026-11-03, before the set-up above). After a
  SUCCESSFUL COPY a second one works (measured 2026-11-08): in one run, ALPHA:DATA to
  BMTEST-1 with mode OV, then BETA:DATA to the same volume with mode AP, "File(s) copied: 1"
  each; a restore of the whole volume listed both and brought both back byte for byte.
  A second COPY after a failed one was not tried again with the set-up above.

**Fixed in the install script (2026-11-04), `tools/installs/backup-manager-b02/`:**

- **Error 33626 (octal)** on `(SYSTEM)SWAP-FILE-0:SWAP` at BM-OPERATOR start. The
  `IMAGE-NO-COMPARE-FILE` lines in BM-PARAMETER name files that are not on the pack; this
  machine's ND-500 swap file is `(PACK-ONE:SYSTEM)SWAP-FILE:DATA` (LIST-SWAP-FILE-INFO 0).
  ND's notes say to edit these lines for the machine (ND-895055-3A "Information and Hints",
  ND-895560-2 "Defining Extra Swap-Files"), at most 12 of them (ND-896058-4 item 27). The
  script now asks the ND-500 monitor for the swap files and writes them in
  (`bm_parameter.py`, test `bm_parameter_unit`).
- **"An internal error has occurred ... Library UE-ERMSG-EN-D' not found"** on the first COPY
  of a fresh pack. B02 needs the message file `(SYSTEM)UE-ERMSG-EN-D..:ERR`, does not ship it
  and does not check for it (ND-895055-1A says B04 fixed this). The script copies
  `UE-ERMSG-EN-D05:ERR` from floppy 211075C03-EN-01D (md5 be8441322f2c65076c48ecc3b4468eda).
  `UE-ERMSG-EN-C05` from BACKUP-SYSTEM is not taken.
- **A fresh pack also needs the streamer set up** (SCSI streamer 1 in S3-CONFIG and
  `@SET-PERIPHERAL-FILE "STREAMER-1" 2226B`); without it DEVICE-FUNCTION answers ILLEGAL
  PARAMETER and DEFINE-MASS-STORAGE-UNIT NO SUCH DEVICE NAME. That is a machine set-up step,
  not part of this install script.

**The install chain on `ND5000.IMG` (2026-11-04):** that pack now runs a boot batch
`(SYSTEM)LOAD-MODE:BATC` (XMSG, START-SERVERS, ND-500-MON LOAD-CONTROL-STORE and
START-SWAPPER) at every boot. The install scripts start the ND-5000 themselves, so on that pack
they get "Other user(s) already logged on ND-500(0)", and PROMAN messages land in the middle of
installer questions. The chain passed all five steps from a copy with that batch file removed.
Not decided: whether the scripts should detect and use a running ND-5000.

**Fixed in the emulator on the way (2026-11-02 and 2026-11-03):** CNREK cleared the wrong
page-table slots, so the ND-500 monitor never answered on ND-110/ND-120 (`src/cpu/cpu_instr.c`);
the 3RMICV CPU parameter is 0x0038, the ACCP model answer, not 0x03E1 (nd500x); the 26B
(3WMONCO) answer copy goes through the process's MMU and a missing page is reported as page
fault 46B and the 26B resent (MP-P2-N500.NPL 135641), with MICFU left at 26B until the copy is
done (`MSG_CON10` @015715-015716). nd500x listings decode through the trap-free MMU peek
(6469a3c, test `listing_decode`). `MFBUS_CODE_AT_MON=nnn` logs the code round a monitor call's
resume address and the ENTS frame chain; `--log=mms:info` logs every ND-5000 monitor call, its
answer bytes and every MON 50B file name.

**Ruled out:** the four NUCLEUS instructions that ND microcoded on the ND-5000 (`SEND`, `RECVE`,
`GETINF`, hole move) are not in nd500x, but no illegal-instruction trap happened in the backup
or the restore, so a file copy to the streamer does not use them.

## DAP debugger (`src/debugger/`, `external/libdap`)

### D1. The debugger serves only the first client for the life of the process (fixed)

**Found by:** connecting a second time to one `--debugger --port=4790` run, 2026-10-31.

**Shows up as:** after the first client disconnects (MCP `debug_disconnect` with
`terminate=false`), a new client's `initialize` gets no answer at all and times out, from both
the MCP tool and a plain socket client. `ss -tnp` then shows the emulator still holding the first
client's socket in `CLOSE-WAIT` (its fd 5), and every later connection sits in the listen
queue, never read.

**What is known:** the server does not notice that its client has gone, so it never closes that
socket or accepts the next one. Whether this is in nd100x's debugger thread
(`debugger_thread`, `dap_server_run`) or in libdap's TCP transport is not traced yet. Until it
is fixed, one debugging session has to do everything over a single connection.

**Cause (2026-12-22, traced with strace on the debugger thread):** two faults, one in each place.
- libdap: a client that closes its socket in an orderly way makes `recv()` give 0 and set no
  errno. `dap_server_run()` tells "no data yet" from "the client is gone" by errno alone, and the
  last errno was the EAGAIN that `dap_transport_accept()` sets on purpose when its 100 ms wait
  ends. So the server read the closed socket again every 10 ms, forever (strace: `recvfrom(...)
  = 0` without end), and never accepted the next client. A client that closed with unread data
  sent a reset instead, which was seen; that is why it worked now and then.
- nd100x: the booted machine's debugger loop (`debugger_thread`) ran only while the server ran,
  so once the first client was seen as gone it ended and asked the CPU to shut down. The
  disconnect handler's own comment already said a detach must leave the machine running for a
  new client; only `debugger_serve()` did that.

**Fixed:** libdap 1291fe7 (b93002c corrects its BUGS number): `recv()` 0 sets ECONNRESET, with a
check in `tests/test_transport_reconnect.c` that failed before. nd100x: the loop keeps serving
for the booted machine too and ends only when `debugger_stop_thread()` asks or on an error; a
disconnect always ends the client. `tests/dap_reconnect.py` (ctest `dap_reconnect`): a client
that sends disconnect, one that just closes, then one with terminateDebuggee; it failed before.
Debug and Release ctest 139/139.

**A third fault, found by CI (2026-12-22, a44d00b):** `dap_reconnect` failed in the ASan/UBSan job
(and once in a local parallel run): the machine had ended after the first client left. The test
now keeps nd100x's output and prints it on a failure; with the sanitizer build it failed 1 run in
3 and showed exit status -13: SIGPIPE. After the client had closed, the server wrote its last
events to the closed socket; the second such write raises SIGPIPE, whose default action ends the
process. Timing decides whether a second write comes, which is why it showed in the slower
sanitizer build. Fixed in libdap 9f06930: every send() uses MSG_NOSIGNAL (SO_NOSIGPIPE on the
accepted socket where there is no MSG_NOSIGNAL), so the write gives an error and the server goes on;
`tests/test_transport_reconnect.c` writes twice to a gone client and was killed by signal 13 before
(exit 141). After it: 15 sanitizer runs of `dap_reconnect`, no failure.

### D3. A step's temporary breakpoints stay armed when a user breakpoint ends the step (fixed)

**Found by:** the step-over fix of 2026-11-21 (commit 8adda2b), by reading the code path it uses.

**Shows up as:** a `next` over a call sets two temporary breakpoints (the word after the call
and the word after that). If a user breakpoint inside the called routine stops the run first,
the step ends there, but both temporary breakpoints stay armed. A `continue` then stops at one of
them later, with no breakpoint of the user's at that place.

**What is known:** a new step removes any temporary breakpoints left over, and a temporary
breakpoint that fires removes all of them. A stop for any other reason (user breakpoint, pause)
does not.

**Fixed 2026-11-23.** Any stop now ends the step that was running: `bkpt_step_end()` in
`src/cpu/cpu_bkpt.c` removes the step's temporary breakpoints and its pending single step. It is
called when a breakpoint other than a logpoint stops the run (`bkpt_check_hit`), when a watchpoint
stops it (`cpu_watchpoint_triggered`, `src/cpu/cpu.c`) and when a DAP pause holds the CPU
(`cmd_pause`, `src/debugger/debugger.c`). Test: `tests/test_bkpt_context.c`, "step over a call, a
user breakpoint inside the routine ends the step" - a next over a JPL with a user breakpoint in the
routine stops at the breakpoint, and a continue then runs through the return word to the end
without a stop. It failed 2 of 28 checks before the fix and passes 28 of 28 after. The watchpoint
and pause paths have no test of their own.
### T1. On Windows, `nd100x_expect_unit` fails its two FetchImage download tests

**Found by:** a full ctest of a w64devkit (MinGW) build on Windows, 2026-11-22.

**Shows up as:** the two FetchImage tests of `tools/nd100x_expect.py`'s unit tests stop with
"WinError 3, the system cannot find the path specified: ''" - a path that is empty by the time it
is used. The other 101 of 102 tests pass on Windows. CI does not see it: ctest runs only in the
Linux ASan job.

**What is known:** nothing beyond the message; the empty path's origin is not traced yet.
### D4. Clearing a file's breakpoints answers "Command failed"

**Found by:** the PLANC debugging work in nd-lang (planc-run --debug), 2026-11-22.

**Shows up as:** a DAP `setBreakpoints` request for a source file with an empty breakpoint list -
what VS Code sends when the last breakpoint in a file is removed - gets the answer
"Command failed" instead of success with an empty list.

**What is known:** the DAP specification says an empty list clears the file's breakpoints and is a
normal request. Where nd100x or libdap turns it into a failure is not traced yet.
**Fixed 2026-11-22.** cmd_set_breakpoints (src/debugger/debugger.c) refused a list of length 0
("Missing required breakpoint information") and returned before it cleared anything, so the old
breakpoints stayed armed: a program stopped again where the client had removed the breakpoint
(nd-lang tests/nd100debug/planc_dap_locals_test.js, BE01, after continue). An empty list now clears
the source breakpoints and answers success. Measured: planc_dap_locals_100 ends with the right
output; ctest 107 of 107.

### D5. A Release build with --debug: the BRF linker never gets its first command (DA3 of nd-lang)

**Found by:** the debugger-views work in nd-lang (tests/nd100debug/planc_dap_views_test.js), 2026-11-22.

**Shows up as:** `planc-run --on 100 --debug 4793 tests/oracle100/DA3.PLNC` with nd100x built
`-DCMAKE_BUILD_TYPE=Release` stops in the load step: load.log ends at the linker's first `Brl:`
prompt and no `PROGRAM-FILE` command follows ("the linker did not come back in time"). Measured
twice, once alone. The same run with a Debug build of the same source loads and passes (5 times,
also 5 sessions side by side), and so does `planc-run` without `--debug` on the Release build.
BE14 and DR3 with `--debug` load on the Release build. The BRF of DA3 is the same with and without
`planc -g` (compared byte for byte), so the program file is not the difference.

**What is known:** nothing more; whether the Release build reads uninitialised memory, races
on the console, or something else, is not traced. Until it is, run the debugger tests on a Debug
build.

**Not reproduced (2026-11-22, later the same evening):** nd100x Release built from 09ee66b
(the commit with the views work), nd-lang c42475fd, the same `planc_dap_views_test.js DA3`
run eight times one after the other, alone, on port 4797: 53 of 53 checks every time, the load
never stopped. One of the two stalls above happened while a second agent's debug client
was connected to port 4793, the port of that DA3 run (reported by that agent); the other was
measured alone. The entry stays open until a stall is seen again and traced, or the cause
of the alone run is found.

**Measured 2026-11-23 (not reproduced; cause still unknown).** Seen a third time in the nd-lang gate
run of 2026-11-22 23:36 (Debug build, many nd100x side by side), and a fourth time in the same run
WITHOUT the debugger:

- DA3 with `--debug 4793`: the boot ran, ESCAPE was answered with the banner and `ENTER `
  (complete, with its space), `NPC\r\r` was written to the console fifo, and in 30 s not one
  character came back. The session log (`session.log` of that run) has one oddity beside that:
  the banner that answers ESCAPE is stamped 12.14.16, 2 min 9 s of machine time after the last
  start-up line (12.12.07). In a good run of the same pack it is 17 s (12.12.07 to 12.12.24).
  The clock is `rtc = ticks`, so the machine ran those two minutes; the script presses ESCAPE
  again at least every 3 s until `ENTER` comes, and the log holds one banner only, so ESCAPE presses were
  lost before the log-in text was too (an ESCAPE that reaches SINTRAN prints a banner each
  time: measured, one banner per press at 0.1 s apart). No `emulator.err` was kept.
- nd-lang `e2e_nd100` probe DA9 (no debugger, no `--debug`): the linker answered
  `LIBRARY-MODE ON` with its `Brl: ` prompt, `LOAD PLANC-1BANK-F00` was sent, nothing came back
  in 60 s (`load.log` of ODA9; the reported "a program file shorter than its header" is the empty
  `ODA9.PROG` the stopped load left). The same session had loaded 100+ probes before it.
  So the stall is NOT tied to the debugger.

**Tried to reproduce, all passed:** 38 `planc-run --on 100 --debug` runs (14 side by side,
then 24 side by side with 16 busy-loop processes, load average 20 on 20 cores) and 28 boots
driving the log-in by hand (no debugger; log-in text 0 to 0.6 s after `ENTER`, a second ESCAPE
0 or 0.3 s before it, ESCAPE every 0.2 to 0.6 s from the last start-up line on): the log-in text
was echoed every time.

**Ruled out by reading the code:** the POSIX reader (`src/ndlib/keyboard.c`
`read_raw_sequence`) takes bytes with `poll`+`read`, one event per call, and a `read` that
returns 0 or -1 only ends that call; nothing is thrown away. The 0xFF control framing eats bytes
only after a 0xFF byte, which the scripts never send. The telnet server is off by default.

**A real path that loses console text, not shown to be this stall:** in the main loop
(`src/frontend/nd100x/nd100x.c`, the key loop after `kbd_read_key_event`) every byte read while
the CPU is `CPU_PAUSED` or `CPU_BREAKPOINT` goes to `debugger_kbd_input`, which drops it, and
treats `q` as "shut the machine down" and a blank as "run one instruction". With `--pipe` and a
debug client that has the machine stopped, text the driver writes is lost that way. In the DA3
failure no client was connected (the test attaches only after "attach now", which never came).

**Next, to find it:** keep `emulator.err` and the fifo text of a failing run (nd-lang
`planc100-oracle.sh` deletes the run folder), and add a byte log of the console input path
(bytes read from stdin, bytes queued to the terminal, bytes taken by the CPU) so the next stall
shows where the text stops.

**Not reproduced again (2026-11-30, nd100x 6c4934c).** The input trace (`ND100X_INPUT_TRACE`) is in
and nd-lang's `planc100-oracle.sh` keeps it on a failure. Tried, while other emulator runs
loaded the machine: nd-lang's ND-100 debugger tests (`ctest -R "dap.*100" -j4`, 16 tests) 8 rounds,
128 runs, all passed; and three `planc100-oracle.sh --batch` sessions side by side, one boot each over
120 probes of `tests/oracle100` (360 compiles, loads and runs): no step waited in vain for a prompt.
Written up in nd-lang `docs/measurements/moncalls-lane2-2026-11-30.md` section 6. Still open.

**Not reproduced again (2026-12-10, nd100x 7569c5a built Release).** Two loads, both with
`ND100X_INPUT_TRACE` on every run, on private copies of `BIGDISK0-K-100.IMG`:

- 960 boots, 16 side by side: ESCAPE every 3 s until `ENTER`, log in as SYSTEM, `WHO-IS-ON`.
  959 passed. The one failure was the driver, not the console: the log-in was echoed and `@` came,
  then the start-up job's messages (XROUT, ENNS0, `START COSMOS BASIC MODULE`) were printed after
  the `@`, so a wait for "`@` at the end of the screen" never matched.
- 24 `planc100-oracle.sh --batch` sessions of 150 sources of `tests/oracle100` each, 12 side by
  side (load average 14 to 16 on 20 cores): 3,600 compiles, loads and runs. No step reported
  "did not come back in time".

In the traces of the 12 sessions running at the end (241,942 typed bytes) every byte has its
`K` (read), `Q` (queued) and `C` (taken by the card) lines, and there is no `O` (queue full),
`X` (no screen to take it) or `D` (given to the debugger) line. So in these runs nothing was lost
between stdin and the card. The trace has no line for the CPU reading the data register (IOX 300)
or for writes to the input control register (IOX 303), so a stall where the bytes reach the card
and SINTRAN does not take them could not be told apart in this trace. What SINTRAN writes to IOX 303
in a normal boot and log-in (measured with `--log=term:debug`): 44205B 73 times, 44005B 6 times,
44004B once, 20B (device clear alone) once; never device clear together with interrupt enable.
Still open; the next failing run's trace is still what is needed.

**The trace now covers the read side (2026-12-10, nd100x a72fab1).** `ND100X_INPUT_TRACE` also
writes `R <device> <byte>` when the CPU reads the input data register (IOX 300; the value read, 0
when no character was ready) and `I <device> <word>` when it writes the input control register
(IOX 303; the whole word, six octal digits). Same switch, same file. So in the next failing run's
trace a byte with its `C` line and no `R` after it is one the card held and SINTRAN never read, and
the `I` lines show whether input interrupts were on at the time. Test `terminal_trace_tests`.
Not run against a stall yet: none has been seen since the change.

**A real way to lose console text, found and fixed 2026-12-11 (not the --pipe stalls above).** The
card's input queue is filled on other host threads too: the telnet server's client thread
(`src/ndlib/telnetserver.c` client_thread_func, through inputFunc = terminal_queue_key_code) and the
DAP thread (`src/debugger/debugger.c`), while the CPU thread empties it (terminal_tick,
terminal_take_queued_key). Its count was a plain `volatile size_t`, so a `count++` on one thread and a
`count--` on the other could lose one of the two. New test `terminal_queue_threads` (one thread puts in
2,000,000 bytes, the other takes them): on the old code byte 160 came out as 0 instead of 160 and the
putting thread then waited for room forever; with `count` made `_Atomic` every byte comes out once, in
order (5 runs, 0.2 s each). This does NOT explain the stalls above: those runs used `--pipe` with no
telnet and no debugger client, and with `--pipe` the main loop puts keys in and runs the CPU on the
same thread (host_tick after machine_run in main). D5 stays open for them.

**Not reproduced again (2026-12-11 and 2026-12-12).** What was tried, in short, so the next try does not
repeat it:

- 2026-12-11: nd-lang `planc100-oracle.sh` runs the ND-100 shell lane by default now (no SINTRAN boot,
  no console), so a D5 run needs `ORACLE_SHELL=0`. It also takes the ND-100 lane lock
  (`/tmp/nd100-lane.lock`): sessions started side by side wait for it one after the other, and when a
  time limit stops them they end in the same second with exit 2 and no text. That was a false alarm, not
  D5 (nd-lang ec9832d7 makes the script say it waits and why it exits 2).
- 2026-12-11: 8 sessions really side by side (each its own `ND100_LANE_LOCK`), 40 sources of
  `tests/oracle100` each, nd100x 6d1564b Release, `ND100X_INPUT_TRACE` on: 320 compiles, loads and
  runs, the same results in all 8, no step waited in vain.
- 2026-12-12: the trigger of the first report once more: nd100x 6e7846b built Release,
  `planc-run --on 100 --debug PORT tests/oracle100/DA3.PLNC` with `ORACLE_SHELL=0` and the input trace on.
  The linker took `PROGRAM-FILE "DA3"` and every command after it (load.log ends with `Brl: EXIT` and `@`),
  and the run reached "attach now". Not reproduced.

Cause still unknown. Open until a failing run's input trace (K/Q/C/R/I lines) is caught.

### D6. Setting the breakpoints of one source file removed those of every other file (fixed)

**Found by:** the two-unit debug test of nd-lang (`tests/nd100debug/planc_dap_units_test.js`, MA1 +
MA2), 2026-11-23.

**Shows up as:** a DAP `setBreakpoints` request for MA2.PLNC, sent after the one for MA1.PLNC,
left only MA2's breakpoint armed: the program ran past the breakpoint on MA1 line 15 and stopped
first in MA2. DAP says a `setBreakpoints` request replaces the breakpoints of its own source only.

**Cause:** `cmd_set_breakpoints` (`src/debugger/debugger.c`) cleared every user breakpoint
(`bkpt_manager_clear_type(BP_TYPE_USER)`), whatever its source file, and the breakpoint entry
did not record a source file.

**Fixed 2026-11-23.** A breakpoint entry has the field `source` (`src/cpu/cpu_types.h`), set by
`bkpt_manager_set_source` for the breakpoints a request adds; the request removes only the
breakpoints of its own source (`bkpt_manager_clear_source`, `src/cpu/cpu_bkpt.c`), also when
its list is empty. Tests: `tests/test_bkpt_context.c` ("setBreakpoints of one source keeps the
breakpoints of another") and the nd-lang test above, which failed with the stop in MA2 before the
fix and passes 13 of 13 checks after.

### D7. A hit condition never fires: the hit counter is never counted (fixed)

**Found by:** reading the code, 2026-12-12 (debugger capability review).

**Shows up as:** a breakpoint with a `hitCondition` of N (1 or more) never stops; `"0"` or any
non-number stops every time. The DAP server advertises `supportsHitConditionalBreakpoints`.

**Cause:** `entry->hitCount` is set to 0 when the breakpoint is added (`src/cpu/cpu_bkpt.c:296`)
and only compared afterwards (`cpu_bkpt.c:579`, `hit_ok = (bp->hitCount == hit_cond_val)`);
nothing increments it. `setInstructionBreakpoints` also passes NULL as the hit condition
(`src/debugger/debugger.c` ~4720).

**Fixed 2026-12-31.** `count_hit` (`src/cpu/cpu_bkpt.c`) counts every time the breakpoint is reached
with its condition true. `N` or `== N` stops the Nth time; `>= N`, `> N`, `<= N`, `< N` and `% N` (every
Nth time) work too, for source, instruction and function breakpoints; anything else is refused when
the breakpoint is set. Tests: `tests/dap_debugger.py` (`hit_conditions`), `tests/test_debug_calls.c`.

### D8. Reading virtual memory fails at an address the CPU is executing

**Found by:** a live run on SINTRAN L07, 2026-12-12 (own nd100x on port 4719, copy of
`SMD0-org.IMG`).

**Shows up as:** stopped at a breakpoint at PC=057173 (`GFILI`, PIL 1, PCR 021606),
`readMemory` of `0x5E7B`, `ispace:0x5E7B` and `0x5E7B@1` all answered "unreadable" (0 bytes),
and `disassemble` at the same address gave `??????`. The reply for `0x5E7B@1` echoed the address
without `@1`. `phys:0x0` read correctly in the same session. Cause not found. Open.

### D9. A memory watchpoint silently drops its condition (now refused)

**Found by:** reading the code, 2026-12-12.

**Shows up as:** `setDataBreakpoints` with a `condition` or `hitCondition` is answered verified,
and then stops on every access: libdap parses both (`external/libdap/libdap/src/dap_server_cmds.c`
~1154-1214) but `cmd_set_data_breakpoints` (`src/debugger/debugger.c` 4926-5062) never reads them,
and the watchpoint entry has no condition field. So "watch this word, but only when PCR selects
page table 4" cannot be set. An access type other than read / readWrite also becomes write
without a message (~5008-5019).

**Changed 2026-12-31.** A watch with a condition, a hit condition or an unknown access type is answered
`verified: false` with the reason. A condition on a watch is still not possible. Test:
`tests/dap_debugger.py` (`conditions_that_cannot_be_read`).

### D10. A condition with a syntax error is answered "verified" and then never stops (fixed)

**Found by:** reading the code, 2026-12-12.

**Shows up as:** the breakpoint is listed as verified; on each hit the evaluator fails, a WARN is
logged and the CPU does not stop (`src/cpu/cpu_bkpt.c` ~561-572). The condition is not parsed
when the breakpoint is set (~292), so the client is never told. A silent run then looks like
"the code was not reached".

**Fixed 2026-12-31.** The condition is read when the breakpoint is set (`expr_eval_check`,
`src/cpu/expr_eval.c`), without using the values of that moment, and one that cannot be read is
answered `verified: false` with the reason. Test: `tests/dap_debugger.py`
(`conditions_that_cannot_be_read`).

### D11. A debugger read at a breakpoint stopped nd100x: "stack smashing detected" (fixed)

**Found by:** a live run of NOTIS-BG on a copy of D102 (`BIGDISK0-K-102.IMG`), 2026-12-12,
`build/bin/nd100x --boot=smd --cputype=ND120CX --fpp=48 --port=4793`.

**Shows up as:** an instruction breakpoint at 017757 with the condition `PIL == 1 && PCR == 004404`
stopped; the client then sent `evaluate` (context `watch`) for `PCR`, `[017755]`, `X`, `[X]`, ...
The first three were answered (004404, 050127, 032640). There was no answer to `[X]`; nd100x printed
`*** stack smashing detected ***: terminated` and ended with "Aborted (core dumped)". In earlier runs
the same day `[017755]` and `[020104]` were answered without trouble; with `[X]` left out of the list
the run went through.

**What is known:** the `[ ... ]` code in `src/cpu/expr_eval.c` (~414-424) calls
`mms_read_virtual_memory(val, false)`, that is, it reads through the normal page table. 032640 is a
data address the program reaches through the alternative page table (`STF ,X`). GUESS, NOT VALIDATED:
a read of a page the normal table does not map goes into the page-fault path while the debugger
runs, and that path overwrites the stack. Not yet reproduced on its own; the core file was not kept.
**Second time, 2026-12-12:** a write watch `V:020104@1` stopped (PCR 004404, P 143452, after
`STA ,B -156` wrote 020104 through the alternative page table); `PCR` and `P` were answered, then
`evaluate [020104]` got no answer and nd100x ended with the same "stack smashing detected". Both
times the crashing request was a `[ ... ]` memory read while the CPU was stopped by the debugger;
`[020104]` at an instruction breakpoint earlier the same day was answered.

**Cause:** the `[ ... ]` read in `src/cpu/expr_eval.c` was the CPU's own read
(`mms_read_virtual_memory`). For a page whose entry has no permission bits it went through
`mms_check_page_protection`, which updated PGS and called `mms_handle_pf` -> `cpu_interrupt(14,
1 << 3)`; that sets IID and does `longjmp(ND100_CPU->trap)` (`src/cpu/cpu.c`). From a debugger
request that jump leaves the debugger thread for the CPU thread's `setjmp` in `cpu_run`. A ring
violation goes the same way through `mms_handle_mpv`. `src/debugger/debugger.c` already warns of
this jump for its own reads (~1385, ~4155, ~5877). The carving session ran the case under gdb 4
times of 4. Measured in `tests/test_bkpt_context.c` before the fix (paging on, page 5 with no
permission bits, condition `[012000] == 0`): PGS 040005, IID 000010 after the breakpoint check.

**Fix:** the read goes through `Dbg_ReadVirtualMemoryISpace` (`src/cpu/cpu_mms.c`): the same
page table (PT field of the PCR of the current level), no PGS update, no interrupt, no jump. An
address that is not mapped or not in memory is the error "address is not in memory or not in the
page table": a breakpoint condition is then a condition error (logged, no stop, see D10), and
`evaluate` answers the error. Test: PGS and IID stay 0, an evaluate outside `cpu_run` returns with
the error, a mapped word compares equal and stops.


### D12. "phys:" watch addresses: refused by setDataBreakpoints, read as DECIMAL by dataBreakpointInfo

**Found by:** a live run on lane 2 (SINTRAN III VSX/500 L, nd100x `--pipe`, the debugger on a
private port), 2026-12-24, while a write watch on a user entry never fired.

**Shows up as:** a physical write watch set with the long prefix `phys:` never stops, with nothing
a client notices.
- `setDataBreakpoints` with dataId `phys:71446` answers `{"id": N, "verified": false, "message":
  "Invalid dataId format"}`. `cmd_set_data_breakpoints` (`src/debugger/debugger.c` ~4966-5000)
  knows only the one-letter prefixes `P:` `I:` `D:` `V:`; `phys:` is left on the text, and
  `strtoul(addr_str, &endptr, 8)` stops at the `p`. The reply still carries an id, and a client
  that reads only the id (or only `verified` of a later reply) carries on as if it were set.
- `dataBreakpointInfo` with name `phys:71446` answers dataId `P:213426`: 71446 read as a DECIMAL
  number (71446 = 0213426). `cmd_data_breakpoint_info` (~4776-4846) strips `phys:` and parses the
  rest with `strtoul(lookup_name, &endptr, 0)`, so a bare number is decimal, a leading 0 octal,
  0x hex. `phys:0x7326` gives `P:071446` (right). A client that turns `phys:<octal>` into a watch
  through this request arms it on a different word, and it never fires on the one meant.
- The dataId it returns (`P:` + octal) is then read as octal by setDataBreakpoints, so the two
  requests do not agree on how to read the same digits.

**Steps:** connect, `initialize`, `attach` `{"pid": 1}`; `dataBreakpointInfo` `{"name":
"phys:71446"}` (answer `P:213426`); `setDataBreakpoints` `[{"dataId": "phys:71446", "accessType":
"write"}]` (answer verified false, "Invalid dataId format"); `setDataBreakpoints` `[{"dataId":
"P:71446", "accessType": "write"}]` (answer verified true).

**Positive control, same run:** a word found changing between two `readMemory` reads 3 s apart
(physical 010741, read as `phys:0x...`), watched as `P:10741`, stopped at P=010761 with EA=010741.
So the watch itself works; only the address text goes wrong.

**What to decide when fixing (not done here):** one rule for a bare number after `phys:` in both
requests (octal, as the `P:` dataId and the ND convention, or the base-0 rule everywhere), and
setDataBreakpoints either taking the long prefixes or answering with an error a client cannot miss.
Open.

**Same rule in libdap's memoryReference parser (added 2026-12-24):** `disassemble` with
memoryReference `114552@1` listed from 137570, not from 114552: 114552 read as DECIMAL (0x1BF78,
cut to 16 bits 0xBF78 = 137570 octal). `0114552@1` (a leading 0) listed the right words, and so
did `062117@1`. The parse is libdap's `parse_memory_reference` (`external/libdap/libdap/src/
dap_server_cmds.c` ~213-247, at pin 9f06930): it strips `phys:` / `P:` / `ispace:` / `I:` /
`dspace:` / `D:` / `virt:` / `V:` and reads the number with `strtoul(s, &endptr, 0)`. It is called
at ~1367 (disassemble) and at ~1709 and ~1831 (two other requests with a memoryReference; which
ones was not checked). So a bare `phys:<digits>` in those requests is read as decimal too, by the
code; measured only for disassemble. A fix belongs in libdap (root repository first), then the pin.

### D13. At the shell's prompt every request that holds the CPU failed after 10 s (fixed)

**Found by:** the instruction lane (sintranx test plan, GRAFS register test), 2026-12-25:
`--shell -d -p <port>`, `RUN-PROGRAM GRAFS` (a :BPUN with action word 005114B: "CPU held"), then
attach failed and setInstructionBreakpoints failed.

**Measured** (nd100x a05b838, `tests/test_shell_debugger.py`, a held one-word :BPUN): `initialize`
answered in 0.01 s; `attach` answered "Attach failed" after 11.0 s, `configurationDone` failed after
11.0 s, `readMemory` failed after 11.1 s.

**Cause, read in the code:** `cmd_wait_for_debugger` (`src/debugger/debugger.c`) asks for the
pause and waits up to 10 s until the CPU thread grants it (`cpu_get_debugger_control_granted`) or
stands in the input wait of a monitor call (`cpu_debugger_in_wait`). The grant is given only in
`machine_run` (`src/machine/machine.c`). While the shell waits at its prompt for a line, no thread
calls `machine_run`, so neither ever came.

**Fix:** the shell's wait for a command line (`read_line` in `src/frontend/nd100x/nd100x_shell.c`)
carries the same mark as the monitor-call input wait (`cpu_debugger_wait_begin` /
`cpu_debugger_wait_end`): the debugger has the CPU while the shell waits, and the line is carried
out only once the debugger has let go. The test answers all four requests in under 3 s and reads
the loaded word back.

### D14. "continue" does not start a program RUN-PROGRAM held at its start

**Shows up as:** after `RUN-PROGRAM` of a :BPUN with a non-zero action word the shell prints "Use
the debugger to run it", but a debugger `continue` cannot run it. Read in the code (not measured):
the load leaves the CPU `CPU_STOPPED` (`src/ndmon/nd100_run.c`, `nd100_run_load`), `cmd_continue`
(`src/debugger/debugger.c`) starts only a CPU that is `CPU_PAUSED` or `CPU_BREAKPOINT` and answers
an error otherwise, and the shell, waiting at its prompt for a line, has no way to see that the
debugger wants the program to run and hand control to the run loop (`SHELL_RESULT_RUN`). Needed by
the GRAFS register test (set the registers at the start, then run). Open: what "continue" on a held
program should do in the shell (start it as RUN-PROGRAM of an autostart image does) is to be built
with a test that fails first.

### D15. Stepping, launch and slow clients: the faults found over a real connection (fixed)

**Found by:** `tests/dap_debugger.py`, written 2026-12-31 to look on nd100x for debugger faults that
were measured on another emulator. What was wrong here, and is not any more:

- A step over or out in a routine that calls itself ended at the innermost return. The open calls are
  now followed while the debugger is on (`src/cpu/cpu_calls.c`), and the step ends when its own call
  is closed. A routine that goes back with a plain P-relative JMP or a conditional jump to a fixed
  address is seen as going back too. Limit: in a routine that calls itself such a jump is taken for a
  jump inside the routine.
- A step out with no call to leave let the program run. It is refused with a message.
- A step on a running machine after an attach was accepted, and a pause refused as "already paused":
  the server took every attach as a stop.
- A launched program ran before the client had sent its breakpoints and `configurationDone`.
- `stopOnEntry` gave three stopped events. It gives one, after the response.
- An output event was sent before the response to `initialize`.
- A restart ended nd100x (signal 11), and answered twice, as did terminate and disconnect. A restart
  keeps the breakpoints now; for a program that was not loaded by a launch it is refused.
- The exception filters "all" and "uncaught" were offered and did nothing. None is offered.
- A log point in a loop gave tens of thousands of lines a second. 100 a second are shown, and one line
  tells how many were left out.
- A client that did not read held the debugger thread for ever; messages now go through a queue with a
  thread of its own (libdap, `dap_transport.c`).
- The machine could stand still for 100 ms after a request (`cpu_run`), or for good when the debugger
  took its request back just before the CPU granted it (`debugger_turn`, `src/cpu/cpu_types.h`).

**Still so:** a register in a log point, `{A}`, is sent as written: only names of the source map are
replaced.

## Program start (`src/machine/machine.c` machine_prog_map_two_bank)

### L1. Page table 2 of a 1-bank :PROG: zero memory here, Bank 1 in lane C's probes (fixed)

**Fixed 2026-12-14.** The cause was MON 33B, not page table 2. Measured on lane 2 with the DAP
debugger (nd-lang `docs/measurements/lane-c-round5-2026-12-14.md`): at the first instruction a 1-bank
:PROG (TAILT, PED-ENG-J) and a :BPUN from LOAD-BINARY (COS-FAU-VSX-E03, XMSG-XROUT-L03) have PCR
004204B (page table 1, alternative page table 1) and status bit 0 (PTM) 0; the 2-bank PTMT has 004404B
(alternative page table 2) and PTM 1. At the word after MON 33B (probes P33A and P33B, and PED-ENG-J at
its MON 34B) PCR is 004404B and PTM is still 0, against the manual's "sets bit 0". So after MON 33B
X-relative references still go through page table 1, which is why the probes read Bank 1, and
page table 2 is a separate area (PED-ENG-J read 0 there through the debugger, its own code through
page table 1). Here MON 33B set PTM (mms_alt_page_table, cpu_mms.c) and every 1-bank start cleared the
2-bank area. Now MON 33B sets only the alternative page table, a 1-bank or :BPUN start has APT = PT =
1, and the 2-bank area is no longer cleared at a 1-bank start (lane 2 kept it: FL2, RD3, RD2). Tests:
test_run_end prog_one_bank_alt_page_table_keeps_ptm and prog_one_bank_keeps_two_bank_area failed before.
PED-ENG-J in the shell prints the same banner and `PED:` as before. Not measured: whether a 1-bank
program's page table 2 maps the same pages as a 2-bank program's Bank 2. The record follows.

**Shows up as:** nd-lang lane C probes on lane 2 (SINTRAN III VSX/500 L on nd100x, round 4 of
nd-lang `docs/measurements/test-system-layout-2026-12-13.md`): a 1-bank :PROG that gives MON 33B and
then reads with LDA ,X reads Bank 1, its own code words included (DMP33: word 2000B gave 153033B, the
MON 33B there; PZ33: words 12B, 1777B, 4000B gave FL0's and FL1's fill), and its writes through
page table 2 reach Bank 1 (FL3, then DMP without MON 33B read FL3's fill) and not the 2-bank area
(FL3, then RD2: 0). Here page table 2 of a 1-bank program is 64K words cleared to 0 at every start,
so those probes read 0, and a 1-bank program between two 2-bank programs clears what the first left
in the 2-bank area (lane 2 kept it: FL2, RD3, RD2 read the fill).

**Against it:** PED-ENG-J (nd-lang `docs/measurements/nd100-compilers-shell-2026-11-30.md`
section 14): lane 2, dumped at its MON 34B after MON 33B, showed its data space through page table 2
as 0, and PED-ENG-J runs as on lane 2 only with the cleared table; with page table 2 = page table 1
it ends with NO ROUTINEERROR HANDLER, ERRETURN=000005B (tried 2026-12-14). What makes the two cases
differ is not known: PED-ENG-J gives MON 34B and 33B several times with other registers set (A 240B,
T 17B); the probes give MON 33B once.

**Next:** measure PED-ENG-J's own reads on lane 2 (a breakpoint at its first X-relative read after
33B), or a probe that gives MON 34B then MON 33B with PED-ENG-J's registers.

### L2. A reentrant subsystem starts with other D and B than SINTRAN III gives it - OPEN

**Shows up as:** BACKUP-SYSTEM-I (segment 130B, from the FORTRAN500 pack), started by `@BACKUP-SYSTEM COPY,...`.
On lane 2 (SINTRAN III VSX/500 L on nd100x, nd-lang MON lane low, boot 57) the stop at its first instruction 171201B
on level 1 read A 0, T 0, X 0, D 144B, B 262B, L 015551B. Here the run's monitor-call log has D 166B and B 201B at its
first call, MON 34B at 171217B (sintranx m14, nd-lang ND-500 lane). Whether the instructions from 171201B to
171216B write D or B was not read, so it is not known that D and B already differ at the start.

Read since (segment 130B disassembled, nd-lang ND-500 lane): the instructions from the start 0 to the MON 34B
(000000 JMP, 000004 STZ I, 000005 JMP I to 015547B, SAX 0, JPL I to 171201B, then JXZ, LDA I, SAT 3, SKP, JMP,
BSET ZRO SSPTM) and those on lane 2's path to 171341B write neither D nor B, so the difference is at entry. Typed
at @ as the first command after a log-in as SYSTEM, as in boots 57 and 59 (sintranx m14, 2026-12-25), the first
call has D 0 and B 0 against lane 2's D 144B and B 262B: no program before left registers, so the reset's 0
stays (ndmonlib BUGS M99, the command processor's own values not modelled). A 0 and T 0 agree with lane 2.

**What is known:** nd100_run_load_reentrant (`src/ndmon/nd100_run.c`) gives a subsystem X, T, A, D, L and B as
the program before left them at its MON 0 (start_registers, ndmonlib mon_nd100_start_registers), and 0 when no
program left any (ndmonlib BUGS M99: lane 2 showed the command processor's own values there, which are not
modelled). Where SINTRAN III takes D and B from at a subsystem start is not carved.

**Not built:** nothing here sets D or B for a subsystem start. The page-table setting and status bit 0 of a
two-bank subsystem are built (test_run_end: "a two-bank subsystem starts with ..."); what SINTRAN III's page
table 2 maps at each page at that start was not read (the debugger reaches no page-table words), so the pages
are left as machine_prog_map_two_bank and ndmonlib mon_nd100_reentrant_enter make them.

**Next:** a lane-2 stop at 171201B and at 171217B (the MON 34B) in the same BACKUP-SYSTEM boot, reading D and B at
both, and a carve of where the subsystem start (S3CP RECOVER 070274B, resident 014164B) loads D and B.

## Test suite

### T2. `shell_commands` failed once in a full `ctest` run, cause not found

**Shows up as:** `ctest` in `build/` on 2026-12-09: test 42 `shell_commands` failed in one full
run of 130 tests. The next full run passed 130 of 130, and `ctest -R shell_commands --repeat
until-fail:15` passed 15 times. The failure output was not kept.

**What is known:** at that moment another session had uncommitted, partly staged edits in
`tests/test_shell_commands.py`, `src/ndmon/` and `external/ndmonlib`, which that test uses. A
change landing between the build and the run would explain it; that session committed
`0c00764` ("shell_commands test to the measured forms after the ndmonlib pin move") minutes later. NOT VALIDATED: the output of the
failing run is gone. If it fails again, keep the output (`ctest -R shell_commands
--output-on-failure`).

Checked again the same day, after that session had committed: three full `ctest` runs in a row
passed 130 of 130. Not seen since. Close this entry if it does not come back.

### T3. `dump_dap` fails now and then in a parallel `ctest`, passes alone (fixed)

**Shows up as:** `ctest -j8` in `build/` on 2026-12-11: test 24 `dump_dap` (`tests/dump_dap.py` against
`test_dap_dump`) failed once in a full run of 133 tests; `ctest -R dump_dap` straight after passed. The same
day nd500x's `dump_dap` (test 100 of 103) did the same: failed in `ctest -j8`, passed alone. Two later full
runs of nd100x (134 tests) passed.

**What is known:** the failure output was not kept, so the message has not been read here. Another session
reported "connection reset" as the message: NOT VALIDATED. If it fails again, keep the output
(`ctest -R dump_dap --output-on-failure`) and look at which TCP port the test uses while other tests run.

**Reproduced and fixed 2026-12-11.** 64 copies of `tests/dump_dap.py` side by side, 4 to 8 rounds: 3 of
768 runs failed with `ConnectionResetError: [Errno 104] Connection reset by peer` on the first read of a
client, while nd100x was still running (its exit status read as None). The port is not the cause: each run
takes its own free port. **Cause:** when a client left, the DAP thread (`src/debugger/debugger.c`, the loop
after `debugger_ndx_server_init`) took the next one by `dap_server_stop` + `dap_server_start`. Stop closes
the client socket and then the LISTENING socket. A client that connected between those two closes sat in
the old listening socket's queue, and the kernel reset it when that socket was closed. Under load the gap
grows. nd500x (`src/debugger/dap_adapter.c`) did the same. **Fix:** libdap 449ee5d adds
`dap_server_end_client` (closes the client socket only; the listening socket stays open, so a waiting
client is the next one accepted); nd100x and nd500x d9ce300 call it. Test: libdap
`tests/test_transport_reconnect.c` puts the second client in the queue before the first is ended; with
stop + start it reads "Connection reset by peer", with the new call it is accepted and reads the reply.
After the fix: 640 of 640 runs of 64 side by side passed, full ctest 134 of 134.

### T4. A Release build with `-Werror` did not compile, and CI did not see it (build fixed; CI gap open)

**Shows up as:** `cmake -DCMAKE_BUILD_TYPE=Release -DHOUSE_WERROR=ON` stops on four warnings that a
Debug build never gives, because GCC's `-Wformat-truncation` and `-Wunused-result` checks need the
optimiser's value ranges:

- `tests/test_shell.c` lines 101 and 109: the SET-/GET-TERMINAL-TYPE stubs copied the whole shell
  line (up to `MAX_CMD_LEN`, 256) into a 64-byte record. **Fix:** the records are `MAX_CMD_LEN` long.
- `src/ndlib/nd_radix.h` lines 89 and 94: `nd_num_text` took any bit width, so the `%0*` field
  width had no bound. **Fix:** a width outside 1 to 32 is written as `<bad width N>` and returns;
  before, 0 bits printed `0B` and 33 bits printed `000000005H`. Test: `test_shell` `test_radix`
  (failed on the old header, passes now).
- `tests/test_winchester_units.c` line 219: `file_word` ignored a failed `fseek`/`fread` and
  compared against a zero word. **Fix:** it stops the test with a message.

After the fix: ctest Debug 134 of 134, Release with `-Werror` 134 of 134.

**Still open:** `.github/workflows/build-release.yml` builds with `-Werror` only in Debug (the
"Configure (Debug, -Werror, ASan + UBSan)" step), so a Release-only warning reaches master unseen.
The workflow was not changed.

## HDLC controller (`src/devices/hdlc/`)

### H3. Programmed I/O on the HDLC card does not work (by design since the COM5025 removal)

**Shows up as:** the same TPE test, `RUN PIO`, prints "No transmitter interrupt": after
an IOX+5 (transmit data) write, transmit status reads 000104 for ever, because nothing
takes the byte and "transmit buffer empty" never comes back.

**Why:** the COM5025 model was replaced by a model of only the signals DMA uses
(`src/devices/hdlc/doc/com5025-removal.md`). SINTRAN uses the card through DMA only.
Before the removal `RUN PIO` failed too, one step later ("No receiver interrupt": the chip
shifted the byte out but no byte came back to the receiver in maintenance mode).

### H4. The TPE monitor stopped at start once: "The clock does not work"

**Shows up as:** one boot of the TPE floppy (`--boot=floppy`, ND-110CX, `--hdlc=1:4797`,
`--pipe`) stopped right after the banner with `==TPE42=> The clock does not work` and
`Fatal error, STOP forced` (1140104 instructions run). Every other TPE boot in the
same session started normally. Cause not found; not seen again.

### H5. Files SINTRAN creates are not in the SMD disc image file after the machine is stopped

**Shows up as:** `tools/examples/hdlc_xmsg_two_systems.py`, SINTRAN K on two machines
(`--boot=smd`, `--smd0=<copy of BIGDISK0-K-100.IMG>`, ND-100/CX). During the run SINTRAN
lists the new files (`FILE 251 : D101.(PACK-ONE:SYSTEM)HDLCW:SYMB;1`) and prints their
contents. After the script stops nd100x (SIGTERM, which nd100x handles: "Caught signal 15
... Cleaning up"), `ndtool -t` on the image files shows neither new file, and B's image still
reads "Directory stamp: not entered" although SINTRAN entered the directory at boot. The
image files' modification times are the moment of the stop, so something was written.

**Fixed 2026-12-20, in the script, not in nd100x.** The script handed each disc to
`Nd100x(..., smd0=disc, work_dir=...)`. With `work_dir` the expect library
(`tools/nd100x_expect.py`, `_copy`) copies the image into that folder and gives nd100x the
copy; `close()` then deletes the copy (`keep_copies=False`). So nd100x wrote a second copy,
that copy was thrown away at the stop, and `ndtool` afterwards read `OUT/K-100.IMG` and
`OUT/K-101.IMG`, which nd100x never opened. B's "not entered" stamp is the one
`ndtool --set-cpu 101` left before the run.

Measured with a one-machine run (K disc copy, `COPY-FILE "H5NEW:SYMB",H5SRC:SYMB`, then
`close()`, i.e. SIGTERM; nd100x answered "Caught signal 15 ... Cleaning up", exit code 0):
- nd100x given the image path itself: after the stop `ndtool -t` lists `(SYSTEM)H5NEW:SYMB;1`,
  2800 bytes. The log shows 509 SMD write transfers; 20942 bytes of the image differ from
  before the run, 83 of them changed between a copy taken at the @ prompt and the stop.
- the same run with `work_dir` (and `keep_copies=True` to look): the kept copy lists
  H5NEW:SYMB, the path handed in does not, and its modification time is the setup time.

So SIGTERM loses nothing: every SMD write transfer is written and flushed at once
(`machine_block_write`: fseek, fwrite, fflush). The script now passes no `work_dir`
(its discs are already copies in OUT_DIR) and the file check counts toward the exit code.

### H6. After the IOX+11 device clear the card never shows carrier (signal detect) again (FIXED)

**Shows up as:** SINTRAN K's own start-up on nd100x. The first IOX+10 read gives 000140
(signal detect 040 + data set ready 100). After SINTRAN's device clear (+11 = 000140)
the receiver set-up read gives 000104 and every received frame 001515: data set ready is
back, signal detect (040) never is. RetroCore's card keeps carrier on and gives 000144 and
001555 in the same places (RetroCore 7bd8530d9). Both cards carry XMSG, file transfers
and logins against each other, so SINTRAN K does not act on the missing bit.

**Cause, read in the code (`src/devices/hdlc/device_hdlc.c`):**
- `hdlc_reset()` sets `data->rxModemFlags.raw = 0` (line 214); the IOX+11 device clear
  calls it (line 409).
- The +10 read copies signal detect, data set ready and ring indicator from
  `rxModemFlags` (mask 0340, lines 289-291 and 1164-1165).
- Data set ready returns because SINTRAN's next +11 writes set DTR (`modem_set_dtr`, line
  426) and the modem loops DTR back as DSR (line 932).
- Signal detect is reported by the modem once, when the connection comes up
  (`hdlc_on_modem_signal_detector`, line 866). The reset throws that copy away and the
  modem never reports it again.

Signal detect is an input from the line; a card-side clear cannot take the line's carrier
away. So the card should not forget it: after the reset it should read the modem's
present state again. What a real card shows here is NOT VERIFIED (no capture from real
hardware). LOKI's NDDeviceCore copied this behaviour, and the nd100x-LOKI interop test
(`tests/test_hdlc_loki_interop.c`) accepts 001515 / 000515, so both change together.

**Fixed 2026-12-21, commit 2eea19c.** `hdlc_reset()` still clears the flags, then copies
the modem's present stored levels (signal detect, data set ready, ring indicator, clear to
send) back in through the new `modem_get_line_inputs()` (`modem.c`); with no line up they
stay 0. Test: `test_device_clear_keeps_carrier` in `tests/test_hdlc_iox.c` failed first
(+10 after the clear 000100, receiver set-up 000144 expected, 000104 got) and passes now.
SINTRAN's receiver set-up read is 000144 and each frame 001555, as on RetroCore. LOKI's
NDDeviceCore has the same fix (its `test_device_clear_keeps_carrier`); the interop test
expects 000144 / 001555 / 000555 and its MD5 totals did not change.

## Guest MON trace (`src/cpu/cpu_guest_mon_debug.c`, ND100X_GUEST_MON_TRACE)

### G1. [GRET] printed another program's registers as the answer, and lost answers (fixed)

**What was wrong.** With ND100X_GUEST_MON_TRACE set, `cpu_guest_mon_trace_return` printed a
`[GRET]` line for the first code that ran on level 1 at the address after the last MON (or the
skip). It did not check that this was the program that gave the MON. Two programs that run the same
code (a shared segment) have the same P, so the other program's registers were printed as the
caller's answer. It also kept only one waiting call (`g_guest_mon_number`): a second program's MON
on level 1 overwrote the first one's, and the first answer was never printed.

**The wrong results it gave.** MON lane high's OR-MAIN-EN-C00 analysis, from lane B's lane-2 dump
(`~/laneB-keep/dump322-OR-MAIN-EN-C00*`, not rechecked by the core lane): the trace showed the
answer as A=5, X=042312B, while the program had really been given A=177777B. Any `[GRET]` line
from a run with more than one program on level 1 may be another program's registers, or may be
missing, and is not evidence until it is checked again with the fix.

**Fix.** One waiting call per program, up to 32. A program is told apart by level 1's PCR (page
table, without the ring bits, `BKPT_PCR_MASK`) and its B register at the call; the answer is
printed only when the same PCR and B run at the address after the MON or the skip. That B stays
the same across a MON for every program is NOT VALIDATED on lane 2; if it does not, the answer is
left out (not printed wrong). A 33rd waiting call is said on stderr, not dropped quietly.
`cpu_run` now tests `g_guest_mon_pending`. Test: `tests/test_guest_mon_trace.c` (two programs on
the same code; a second MON while the first waits), which fails 6 checks on the old code.

### G2. [GRET] never printed for a MON that changes the page tables, 33B and 34B (fixed)

**What was wrong.** G1's fix tells the program by level 1's PCR without the ring bits, and B. MON 33B
(AltPageTable) and 34B (NormalPageTable) change the page-table fields of that PCR between the call and the
answer (APT bits 7-8 and PT bits 9-10; with 16 page tables, bit 2, APT bits 7-10 and PT bits 11-14,
`cpu_mms.c` `pcr_page_table`). So the PCR at the answer never matched the one stored at the call: no
`[GRET]` was printed, and the waiting slot stayed taken.

**The wrong results it gave.** Lane-2 boots of 2026-12-27 (MON lane low, `~/mlow-keep/b<N>-emulator.err`):
boot 339 had 7055 `[GMON 33B]` and 0 `[GRET 33B]`, and 7060 `[GMON 34B]` and 4 `[GRET 34B]`; boot 340 had
8 and 0, 13 and 4; boot 333 had 9 and 0, 16 and 6. A missing 33B or 34B answer in any earlier
lane-2 log is this defect, not evidence that SINTRAN did not answer.

**Not this defect.** Boots 330, 332 and 333 also showed a 143B, 262B and 143B with no `[GRET]`. In each of
them the program gives no later `[GMON]` either (boot 332: the 262B at line 100821 of 101041, nothing after
it with the program's B=075173). The call line does not depend on the PCR, so there the program really
did not go on. Debugger reruns without `LANE2_MON_LOG` (boots 338-340) saw each of those calls return.
Why the program stopped in the first boots is NOT VALIDATED.

**Fix.** The PCR kept for a waiting call leaves out the ring bits and bits 7-14, both page-table fields
(`GUEST_MON_PCR_KEEP` 0x807C in `cpu_guest_mon_debug.c`). Bit 2, the level bits and B still tell
programs apart. Test: `tests/test_guest_mon_trace.c`, a 33B whose answer comes with the APT field
changed and a 34B in 16-page-table mode with the PT and APT fields changed. It failed 4 checks on the
old code and passes now. G1's checks (another program at the same address is not the answer) still pass.

## Unwritten page after 323B is always 0 (`src/ndmon/nd100x_ndmon.c`, `ndmon_page_unwritten`) - OPEN

Read in the code 2026-12-27 (nd100x 87b1a90): when MON 323B gives a page back to the program with words no one
in the run wrote (ndmonlib `nd100_page_unwritten`, BUGS M139), `ndmon_page_unwritten` writes 0 into all 1024
words, every time. Lane 2 (SINTRAN III VSX/500 L on nd100x, nd-lang probes MONFW then MONSW, new-planc
docs/measurements/reentrant-unwritten-page-2026-12-22.md) gives 0 only on a fresh pack. Such a page reads the
terminal's background segment on the disc, the swap copy the last program left there, whichever program it was:
after PMONFW (323B with no reentrant segment, then SPLRE writes its swap copy to the background segment,
RP-P2-SEGADM.NPL 071130B-071134B), MONSWSUB read 062002B in page 2 and 062004B in page 4, and the file program
PMONSW read 062004B in page 4, not its file's 051004B. The 044602B, 011546B, 172761B and 050055B of the
2026-12-09 runs fit this.

What is missing: a swap copy kept per terminal across programs, written where SINTRAN III writes the background
segment and read here. That is new state in nd100x and waits for Ronny (Q140). Not measured on lane 2: how else
SINTRAN III writes the background segment (a swap-out when memory is short, a program's end), and the words after
the first of each page.

Tested: the fresh-pack case only (`tests/test_run_end.c`, "on a fresh pack a segment page ... reads 0").

## Shell: LOAD-BINARY refused with an empty reason (`src/ndmon/nd100x_ndmon.c`) - OPEN

Seen 2026-12-23 on nd100x 6439851, `--shell --nd100-root=<a copy of the test root>`, user SYSTEM:
`LOAD-BINARY F32-MAC-1628C` and `LOAD-BINARY F32-MAC-1628C:BPUN` (the file in SYSTEM) both printed
`LOAD-BINARY: not carried out ()` and ran nothing. The same file typed by name (`F32-MAC-1628C:BPUN`) loads
and starts at 000000B. The text comes from one of the two `printf("%s: not carried out (%s)\n", ...)` lines
that print ndmonlib's `step.why` (in the command step and in the `default:` case of the command switch), with
`why` empty. Which of the two, which command step ndmonlib returned, and why LOAD-BINARY is refused at all,
are NOT VALIDATED. A refusal must name its cause: an empty `why` is a defect on its own. On lane 2 (real
SINTRAN III), `LOAD-BINARY F32-MAC-1628C` loads the file and starts it at 000000B (lane B, 2026-12-23).

Cause, read in the code 2026-12-27: it is the `default:` case of the switch in `nd100x_ndmon_command`.
ndmonlib carries LOAD-BINARY out and answers MON_COMMAND_BINARY (10, `mon_command_line.h`): the host is to
load and start the file. The switch has no case for that answer, nor for MON_COMMAND_RT_LOADER (8, RT-LOADER)
or MON_COMMAND_WAIT (9, HOLD), so all three fall into `default:`, where `step.why` is empty because only
MON_COMMAND_NOT_SUPPORTED sets it. sintranx's shell carries all three out (`src/shell/shell.c`).

- Fixed: `default:` now names the answer's number, for example `HOLD: not carried out (ndmonlib answer 9)`,
  so no answer is hidden behind an empty reason (test `shell_commands`,
  `test_an_answer_the_shell_does_not_carry_out_is_named`).
- Still OPEN: `--shell` does not carry out answers 8, 9 and 10. LOAD-BINARY, PLACE-BINARY, GOTO-USER, HOLD
  and RT-LOADER stop by name and do nothing. Carrying them out is a separate item.


## A :PROG refused with NO SUCH PAGE: memory of the pages it has is not known (`src/ndlib/load_prog.c`, `prog_load`) - OPEN

Lane 2 (SINTRAN III VSX/500 L on nd100x, MON lane low boot 591, 2026-12-27): (EMULATOR)AIM:PROG from cv/BD.IMG,
8320 bytes (5 pages), bank 1 000000B..025260B (11 pages), put on as (SYSTEM)AIM:PROG. Typing AIM printed
NO SUCH PAGE and "@" came back at once. `prog_load` now gives that answer (PROG_NO_SUCH_PAGE, error 22B) when bank 1
needs a page past the file's last page, and writes nothing into memory (tests `load_prog`
`test_bank1_page_past_file`, `run_end` "short :PROG").

Not measured: whether SINTRAN III writes the pages that ARE on the file (here pages 0..4) into the program's memory
before it meets the missing page. Nothing runs either way, so only the next program on the terminal could see it,
as leftovers (lane 2 keeps a terminal's memory between programs, `nd100_run.c`). nd100x writes nothing. To measure:
on lane 2, run a short :PROG like AIM, then a program that reads words in pages 0..4 without writing them first,
and compare with the same run without the short :PROG. Also not measured: a bank 1 that ends inside the file's last
page (a file cut to its length); it still stops with the words-short text.