# Using nd100x

How to start it, what each device does, and the ways to run programs in it. New here? Begin with [Get started](../README.md#get-started).

## Running SINTRAN in the Emulator

The emulator requires a system image file (SMD0.IMG) to run. Place the image file in the project root directory.

To boot a SINTRAN image from an SMD disk

```bash
build/bin/nd100x --boot=smd 
```

Read more about [how to boot sintran](../SINTRAN.md)

To give each copy of an image its own CPU number (needed for XMSG and COSMOS between machines), see [Making a disk image with its own CPU number](CPU-NUMBER-DISK-IMAGES.md).

![Boot Animation](../images/boot.gif)

## Floppy Menu

The emulator includes a built-in floppy disk browser that allows you to browse and mount floppy disk images from the ND100 floppy database.

### Accessing the Menu

While the emulator is running, press **F12** to open the floppy menu.

![Menu Animation](../images/menu.gif)

### Menu Features

* **Browse Database**: View all available floppy disk images from the online database
* **Search Functionality**: Search for floppies by name, reference, or directory content
* **Detailed Information**: View detailed information about each floppy including description, reference and directory content
* **Mount Capability**: Mount selected floppy disks to floppy drive units 0, 1 or 2

### Requirements

* Internet connection (required to download floppy database).
* Terminal that supports F12 key

Floppy database is available directly at <https://ndlib.hackercorp.no/>

## Play Dungeon from a floppy

Dungeon is better known as Zork, the adventure game from MIT. A student at NTH in Trondheim moved it to the Norsk Data machines, and a
floppy with it has survived.

1. Start SINTRAN III, press Esc, and log in as `GAMES`. There is no password.
2. Press **F12**, then `1`. Type `games` and press Enter. The first floppy in the list is the right one.
3. Press **F5** and Enter to insert it in unit 0, and Esc to go back.
4. Tell SINTRAN III about the floppy, copy the two data files of the game to your own user, and start it:

   ```
   ENTER-DIRECTORY GAMES,FLOPPY-DISC-1,0
   COPY-FILE "DINDX:DAT" (GAMES:GAMES)DINDX:DAT
   COPY-FILE "DTEXT:DAT" (GAMES:GAMES)DTEXT:DAT
   (GAMES:GAMES)DUNGEON
   ```

`OPEN MAILBOX` and `READ LEAFLET` are good first moves. The same floppy holds `SKATTEJAKT`, `INVADERS`, `VALLEY` and `LIMERICKS`.

## Interactive shell

Load and run BPUN files directly from the command line without the GUI:

```bash
# Quick start: load programs from a directory
./build/bin/nd100x --monitor --nd100-root=/path/to/bpun/files

# In the shell:
@ LIST-FILES :PROG,TERMINAL  # SINTRAN III's LIST-FILES: user SYSTEM's :PROG files
@ RUN-PROGRAM kernel.bpun    # Load and run
@ SHOW-REGISTERS             # Inspect CPU state
@ EXIT                       # Leave shell
```

**Features:**
- ✅ CLI-driven BPUN loading (no GUI required)
- ✅ Batch automation via scripts (`--script`)
- ✅ INI file configuration (`[runtime]` section)
- ✅ Readline support (history, editing)
- ✅ Works on headless systems and CI/CD

**Documentation:** See **[SHELL_MODULE.md](SHELL_MODULE.md)** for comprehensive guide, API reference, and examples. Quick-start examples at **[SHELL_EXAMPLES.md](../tools/examples/shell/SHELL_EXAMPLES.md)**.

## Booting TPE-MON from floppy and running test programs

The emulator requires a floppy image to boot from. Place the image file in the current directory.

```bash
cp images/Nd-210523I01-XX-01D.img FLOPPY.IMG
build/bin/nd100x --boot=floppy
```

Now you have access to test programs like CONFIG, PAGING, INSTRUCTION and more.

To test the disk controllers with DISC-TEMA, the disk test program on the same floppy, see
[Testing the SMD and Winchester controllers with DISC-TEMA](DISC-TEMA-TESTING.md). It walks
through one session on each controller with the exact screens, and shows how the two react.

## I/O Devices

### Paper Tape Reader (I/O 0400-0403)
Reads BPUN tape images loaded via the `--tape` CLI option or the Glass UI file upload. Used by TPE and SINTRAN as logical device 2.

`--boot=tape` also mounts here: after the octal-ASCII leader is deposited
and started, the **remainder of the boot tape stays in this reader**,
positioned right after the `!`, so the loaded program can read the rest of
its own tape — see "Boot types" above.

### Paper Tape Punch (I/O 0410-0413)
Accumulates punched output in memory. In native mode, output is saved to files in the tape directory (default: `./tapes/`). In the Glass UI, a hex/ASCII display shows punched bytes with a download button.

### Line Printer (I/O 0430-0433)
CDC 9380 line printer emulation. In native mode, output is saved to files in the print directory (default: `./prints/`). In the Glass UI, a dedicated window shows printer output in real-time.

### HDLC Controller
HDLC (High-Level Data Link Control) communication controller, driven the way SINTRAN drives it: by DMA only. The COM 5025 chip is not emulated; a small model of the chip signals the DMA needs stands in for it, so programmed I/O (byte by byte through the chip) does not work (see [src/devices/hdlc/doc/com5025-removal.md](../src/devices/hdlc/doc/com5025-removal.md)). Up to 4 HDLC devices can be configured, each operating as either a TCP server or client for point-to-point serial links, or on a host serial port for a USB HDLC gateway (ESP32 HDLCGW, Pi Pico RC422Dev). Frames carry a CRC-16 checksum on the line; transmit and receive interrupts on levels 12 and 13. Enable with `--hdlc=N:PORT` (server), `--hdlc=N:HOST:PORT` (client) or `--hdlc=N:serial:DEVICE[:BAUD]` (serial port, e.g. `--hdlc=1:serial:/dev/ttyACM0` or `--hdlc=1:serial:COM18`; INI `mode = serial`, `device`, `baud`; see [docs/command-line-options.md](command-line-options.md)). Live status monitoring available via the F12 menu.

### Virtual Screen Switching (Native)
The emulator window shows one screen at a time: the console, one of the extra terminals, or the output of the line printer, paper tape punch or log. **Alt+N** jumps to screen N, and **Alt+1** always takes you back to the console. F12 > 2 lists the screens with their numbers, for example:

```
  [1] Console                  *
  [2] Terminal 36              [Virtual]
  [3] Terminal 37              [Virtual]
  [4] Terminal 38              [Virtual]
  [5] Terminal 39              [Inactive]
  ...
  [9] Line Printer             (output only)
  [a] Paper Tape Punch         (output only)
  [b] Log                      (output only)
```

Alt only covers 1 to 9; screens `a` and up are reached through F12 > 2. You can type on terminal screens only; the printer, punch and log screens just show output. `*` marks the screen you are looking at, `[Inactive]` means the terminal is free for telnet (see below).

If your terminal program eats Alt+digit (many use it for tab switching), use F12 > 2 instead.

Press **F12** for the rest of the menu: floppy browser, screen list, HDLC status, CPU speed, character set, the operator's panel switches, and About.

### National Character Set (Native)
The emulated terminal speaks 7-bit ISO 646, where national variants reuse the ASCII positions `[ \ ] { | }` for accented letters. Select a variant with `--charset=` (off, norwegian, swedish, german) or at runtime via **F12 > Character Set**, which also shows the exact byte mappings. When active, the local console renders those positions as the national letters (e.g. Norwegian `{ | }` -> `æ ø å`, `[ \ ]` -> `Æ Ø Å`) and maps national keystrokes (UTF-8 or Latin-1) back to the matching 7-bit code. This is a local-console presentation layer only — telnet/TCP traffic is always passed through as raw 7-bit and is never translated.

### Telnet Server (Native)
Start it with `--telnet[=PORT]` (default port 9000), or put `telnet = PORT` under `[runtime]` in the config file. Then `telnet localhost 9000` and pick a terminal from the menu.

Out of the box you get terminals 8 to 11 over telnet. Terminals 5, 6 and 7 stay in the emulator window as screens 2 to 4 (Alt+2 to Alt+4). To use one of them over telnet instead, open F12 > 2, press R and then its number. It shows up in the telnet menu straight away. Switch to it in the window again and you get it back.

**No screen on the machine** (started at boot, or as a service): add `--telnet-console`, or `telnet_console = on` under `[runtime]`. The menu then offers the console and all the terminals. Enter still picks the first free terminal, never the console; the console has its own number in the list. The newest 4 KB the console printed while nobody was connected is shown when you connect, so you see the start-up text. When the connection drops, SINTRAN does not notice: whoever connects next continues in the same console session, so log out first. There is no password, so use it only on a network you trust. In the emulator window, Alt+1 takes the console back.

Both menus use the logical device number, not the terminal number, so terminal 8 is listed as `Terminal 39`. Terminals 5-7 are `Terminal 36`-`38`, 8 is `39`, and 9-11 are `48`-`50`. Start with `--verbose` and the start-up log prints the whole list.

Features include:
* Non-blocking accept with concurrent pending client handling
* 60-second auto-disconnect for idle pending connections
* Live monitoring of pending connections with rx/tx byte stats (via F12 menu)
* Per-terminal rx/tx byte counters visible in the Virtual Screen Selector
* Press Enter to auto-connect to the first available terminal
* Race-safe selection: if two clients pick the same terminal, the second gets a "busy" message and a refreshed list instead of a silent redirect
* Immediate disconnect with message when no terminals are free

## Glass Web UI

The emulator includes a glassmorphism browser frontend (the "Glass UI") that runs the full ND-100 emulator in your browser. The live version at **<https://retrocorelabs.github.io/nd100x>** has been upgraded to use this layout.

Build and run locally:

```bash
make wasm-glass-run
```

Features include draggable/resizable floating windows, authentic Norsk Data TDV-2200/TDV-2215 terminal emulation via RetroTerm (with virtual TDV keyboard, VT100 also supported, xterm.js available by config), a full CPU debugger with breakpoints and disassembly, SINTRAN III operating system inspection tools, a hardware page table viewer, Line Printer and Paper Tape device windows, and 5 switchable color themes.

The Glass UI source lives in `template-glass/` (1 HTML, 2 CSS, 35 JS modules, 1 JSON data file). For the full architecture reference, see [GLASS.md](../GLASS.md).

## Gateway Server

The gateway (`tools/nd100-gateway/gateway.js`) bridges the browser-based WASM emulator to local resources that a browser cannot access directly: disk images on the local filesystem, TCP terminal clients (PuTTY, telnet), and HDLC serial links.

```
Remote terminal (PuTTY/telnet) --TCP--> Gateway --WebSocket--> WASM Worker
Disk I/O sub-worker            --WebSocket--> Gateway --fs read/write--> local .IMG files
HDLC TCP client                --TCP--> Gateway --WebSocket--> WASM Worker
```

All traffic is multiplexed over a single WebSocket connection using a binary frame protocol (first byte = message type). Disk I/O uses block-level read/write requests — full disk images are never transferred over the wire.

```bash
cd tools/nd100-gateway
npm install
node gateway.js --static ../../build_wasm_glass/bin --verbose
```

Configuration is in `tools/nd100-gateway/gateway.conf.json`: WebSocket port (default 8765), TCP terminal port (default 5001), HDLC channel ports, and paths to SMD/floppy disk images. The `--static` flag serves the Glass UI with the required COOP/COEP headers for SharedArrayBuffer support.

## Automation & the floppy catalog (`--pipe`)

For scripted runs — automated installs, regression tests, CI — start the emulator with `--pipe` and drive it from Python with the pexpect-style helper `tools/nd100x_expect.py`:

```python
from nd100x_expect import Nd100x

with Nd100x(boot="floppy", image="TPE.img", extra_args=["--mms1"]) as vm:
    vm.expect("TPE>", timeout=60)
    vm.send("PAGING-C02\r"); vm.expect("Test number", timeout=30)
    vm.send("2\r")
    vm.expect("End of test", abort=["ABORTED"])
```

The driver also reaches the **online floppy catalog** (the same database the F12 menu uses), so a script can search it, download an image by md5 or SINTRAN directory name, and hot-swap it into the running machine — e.g. to feed successive install floppies:

```python
vm.mount_catalog(0, md5="2cb9ffb6b37d367bc9d0426cb56fdfda")   # download + mount on unit 0
hits = vm.catalog_matches(directory="N-10-102-I")            # md5 is unique; a dir name may repeat
```

Local files can be hot-swapped too (`vm.mount(unit, path)` / `vm.eject(unit)`), and the C side exposes the same catalog over the `--pipe` control channel (`dbmount` / `dblist`). Full guide and runnable examples: **`docs/pipe-automation.md`** and **`tools/examples/`** (`mount_catalog_demo.py`, `tpe_instruction_nd120.py`).

## Assembling your own programs

Using the assembly tool from Ragge [nd100-as](https://github.com/ragge0/norsk_data/tree/main/nd100-as) you can compile ND assembly to a.out format and load into the emulator.

This assembler is following the AT&T syntax so it differs a bit from the ND-100 MAC assembler.

```asm
lda foo
sta bar
opcom


bar: .word 11
foo: .word 22
```

Remember to end your code with 'opcom' to make the emulator stop executing your code.

Overview of all [assembly instructions](cpu_documentation.md)

## Start options and disks

### Command line options

Every option, with examples, is in **[docs/command-line-options.md](command-line-options.md)**.
It used to sit inline here and ran to over a hundred lines, which pushed everything after it
out of reach. `nd100x --help` prints the same thing.

### Boot types

* `smd`: SMD disk boot (default). An optional unit digit selects the boot unit: `smd0`-`smd3`.
* `wd`: Winchester MASS STORAGE LOAD — 1K words from mass storage address 0
  into core 0 (needs `--wd0`/`--wd1`). An optional unit digit selects the boot
  unit: `wd0`-`wd1`.
* `scsi`: SCSI disk boot. An optional unit digit selects the boot SCSI ID: `scsi0`-`scsi6`. The boot ID must be configured as an `hdd` target with `--scsiN`.
* `bpun`: BPUN paper tape, loaded the way the **ND-100 ROM loader** did.
* `tape`: paper tape loaded the way the **front-panel octal tape load** did (NORD-1 style).
* `cdc`: NORD TSS cartridge-disc boot — the front-panel LOAD button. Reads
  physical sector 0 of the `--cdc=FILE` image into core 0 and starts at
  address 0. (Quirk: argument validation currently still demands an
  `--image=` for this type; pass any file, it is not read.)
* A SINTRAN `:PROG` image is not a boot type: it runs in the shell (`--shell`, `RUN-PROGRAM`).
* `aout`: BSD 2.11 a.out format.
* `floppy`: Floppy disk boot.
* `bp`: reserved (loader not implemented).

#### `--boot=bpun` vs `--boot=tape` — two different historical loaders, not aliases

Both accept a paper tape that begins with an octal-ASCII leader
(`<addr>/`, one octal word per line, `<addr>!`), but they model **different
hardware load paths** and expect **incompatible content after the `!`**:

| | `--boot=bpun` (ND-100 ROM loader) | `--boot=tape` (front-panel octal load) |
|---|---|---|
| ASCII leader | parsed as **metadata only** — its words are *not* placed in memory | every word is **deposited into memory** at the running location counter |
| after the `!` | a **framed binary block**: `[load address][word count][data words][checksum][action]`, copied into memory by the emulator | **raw, unframed bytes** — the emulator does not touch them |
| start address | computed from the header cells (see the boot-entry contract in the NORD TSS docs) | the octal number immediately before the `!` |
| the tape afterwards | fully consumed | **stays mounted in the paper-tape reader (0400)**, positioned right after the `!`, so the just-started program can read the remainder itself |

Use `--boot=bpun` for every framed BPUN artifact: `mac -b` tapes, MINIT,
TSS system tapes, TPE-MON, test programs.

Use `--boot=tape` for self-loading tapes whose deposited ASCII part IS the
loader — the NORD TSS **CDBIN distribution tape** is the canonical case:
its ASCII part is `HLOAD`, which reads the binary `TBOOT` loader from the
reader, and `TBOOT` then reads load blocks and *writes the disc-tagged ones
to the system disc itself*. That only works if the tape remains in the
reader at the exact byte after the `!`, which is what this boot type
guarantees (exactly like the physical tape staying in the reader).

The two cannot be merged: after the `!` the byte streams are mechanically
indistinguishable, and a wrong guess would silently corrupt memory. As on
the real machines, the operator chooses the loader.

```bash
# framed BPUN artifact (mac -b output, MINIT, system tapes):
nd100x --boot=bpun --image=test.bpun

# self-loading CDBIN install tape against the TSS system disc:
nd100x --boot=tape --image=cdbin-boot.bpun --cdc=cdc.img

# then cold boot TSS from the disc alone (the LOAD button):
nd100x --boot=cdc --image=cdc.img --cdc=cdc.img --drum=drum.img
```

### Block devices (Floppy, SMD and SCSI)

Default image file names (looked up in the current directory):

* Floppy: FLOPPY.IMG
* SMD: SMD0.IMG, SMD1.IMG, SMD2.IMG, SMD3.IMG

SMD images can be overridden per unit with `--smd0=FILE` through `--smd3=FILE`.
Other floppy images can be mounted at runtime via the F12 menu.

The SCSI controller (ND-3201/3204) is opt-in: it is only added to the machine
when at least one `--scsi0` through `--scsi6` target is given, so existing SMD
machine configurations are unaffected. Both controllers can be enabled at the
same time with their own disks, and the `--boot` selector picks which one to
boot from.

A SCSI target can also be a streamer: `--scsi1=tape:TAPE.IMG` puts a Tandberg
TDC 3600 at SCSI ID 1. The image is a SIMH `.tap` file, and its size is the
length of the tape. A blank 125 MB cartridge is a file of that size filled with
FF bytes (FFFFFFFF is the SIMH end-of-data marker):

```bash
head -c 131072000 /dev/zero | tr '\0' '\377' > TAPE.IMG
build/bin/nd100x --boot=smd --scsi1=tape:TAPE.IMG
```

The drive is built from the Tandberg TDC 3620/40/60 Reference Manual. What differs
from the real drive:

- COPY and linked commands are refused with ILLEGAL REQUEST.
- Filemarks count as blocks in the block addresses of READ POSITION and LOCATE. The manual does not say
  whether the real drive does this.
- It is always the streamer: there is no SCSI magnetic tape unit (HP 88780 / NDSTK 2925).
