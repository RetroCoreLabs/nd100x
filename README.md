<!-- front -->
# nd100x

[![Build & Release](https://github.com/RetroCoreLabs/nd100x/actions/workflows/build-release.yml/badge.svg)](https://github.com/RetroCoreLabs/nd100x/actions/workflows/build-release.yml)
[![RISC-V (Milk-V Duo)](https://img.shields.io/github/actions/workflow/status/RetroCoreLabs/nd100x/build-release.yml?branch=main&label=RISC-V%20%28Milk-V%20Duo%29&logo=riscv)](https://github.com/RetroCoreLabs/nd100x/actions/workflows/build-release.yml)
[![Latest Release](https://img.shields.io/github/v/release/RetroCoreLabs/nd100x?include_prereleases&sort=semver)](https://github.com/RetroCoreLabs/nd100x/releases/latest)
![Platforms](https://img.shields.io/badge/platforms-Linux%20%7C%20Windows%20%7C%20macOS%20%7C%20RISC--V%20%7C%20WebAssembly-blue)

**Run a Norsk Data ND-100, a Norwegian minicomputer from the 1970s, on your own PC or in a web page.**

<a href="https://retrocorelabs.github.io/nd100x"><img src="docs/images/readme/button-try.svg" alt="Try it in your browser" height="42"></a> <a href="https://github.com/RetroCoreLabs/nd100x/releases/latest"><img src="docs/images/readme/button-download-plain.svg" alt="Download" height="42"></a> <a href="#get-started"><img src="docs/images/readme/button-get-started.svg" alt="Get started" height="42"></a>
<!-- /front -->

One session in an emulated ND-100 with an ND-5000 beside it: SINTRAN III starts, and the editors, the word processor, the charts and the
drawings of the time are all at work.

![A tour: SINTRAN III starts, PED edits a command file, LED shows a PLANC program and its help, S3-CONFIG shows the system settings, NOTIS-WP edits a letter, NOTIS-BG draws two charts, and NOTIS-DRAW shows its symbols.](docs/images/readme/tour.gif)

## Why

Few ND-100 machines still run, and their disks and manuals are spread around the world. nd100x lets anybody start one. It follows the
hardware closely enough to run the original operating systems and programs unchanged.

## What you can do

### Use the original programs

| ![A bar chart of car sales drawn by NOTIS-BG.](docs/images/readme/notis-bg.png) | ![The symbols of NOTIS-DRAW, from a butterfly to a terminal.](docs/images/readme/notis-draw.png) | ![A letter about California in NOTIS-WP.](docs/images/readme/notis-wp.png) |
|---|---|---|
| NOTIS-BG, business charts | NOTIS-DRAW, drawings | NOTIS-WP, word processing |
| ![A command file in the editor PED.](docs/images/readme/ped.png) | ![A PLANC program in the editor LED.](docs/images/readme/led.png) | ![The settings of SINTRAN III in S3-CONFIG.](docs/images/readme/s3-config.png) |
| PED, the editor of the ND-100 | LED, the editor of the ND-5000 | S3-CONFIG, the system settings |

PED and S3-CONFIG are on the disk you get below, and LED is on the disk for [the ND-5000](docs/nd5000.md). NOTIS-WP is on floppies in the
F12 menu. NOTIS-BG and NOTIS-DRAW are not among the downloads.

### Write a program

A four-line BASIC program draws a curve:

![A user logs in as SYSTEM, types a short BASIC program, and it prints a curve of stars.](docs/images/readme/start.gif)

### Use it in a web page

No download or install required: the WebAssembly build has the full terminal, a debugger, and SINTRAN OS inspection tools.

![nd100x in a web page: the terminal window lists the files of user SYSTEM.](docs/images/readme/main.png)

### Run it on a PC or on a very small computer

It runs on Windows, Linux and macOS, on a Raspberry Pi with a screen, and on a Milk-V Duo, a RISC-V board the size of a stick of gum.

| ![SINTRAN III on a small screen connected to a Raspberry Pi 3B.](docs/images/raspberry-pi-3b.png) | ![A Milk-V Duo board with its USB cable.](docs/images/milk-v-duo.png) |
|---|---|
| Raspberry Pi 3B | Milk-V Duo |

### Insert the original floppies

Press F12, search among more than 1,100 Norsk Data floppies, and insert one while the machine runs. This one holds games, and
[Dungeon](docs/user-guide.md#play-dungeon-from-a-floppy) from 1984 is one of them:

![The F12 menu: a search for games finds a floppy, it is inserted, and the game Dungeon starts from it.](docs/images/readme/floppy.gif)

### And more

- **Other systems:** NORD TSS from 1973, and 2.11BSD Unix.
- **ND-500 programs:** put [an ND-5000 processor beside the ND-100](docs/nd5000.md).
- **Several users:** let others log in [over telnet](docs/user-guide.md#telnet-server-native).
- **Single programs:** run one from [the command line](docs/user-guide.md#interactive-shell), without starting an operating system.
- **Your own programs:** [assemble them](docs/user-guide.md#assembling-your-own-programs), and debug them step by step.

## Get started

**In your browser:** open [nd100x](https://retrocorelabs.github.io/nd100x), press Esc when SINTRAN III is running, type `SYSTEM` and press Enter twice.
There is no password.

**On your PC:**

1. **Download the program** from the [Releases page](https://github.com/RetroCoreLabs/nd100x/releases/latest) and unpack it. There are pre-built binaries for Linux (x64, arm64), Windows (x64),
   macOS (arm64), and RISC-V (Milk-V Duo, musl).
2. **Get a disk:** [SMD0.IMG.bz2](https://github.com/RetroCoreLabs/nd100x/raw/main/images/SMD0.IMG.bz2), 5.4 MB. Unpack it and put `SMD0.IMG` beside the program.
3. **Start it,** and log in as above:

   ```
   nd100x --boot=smd
   ```

Now try `LIST-FILES ,,` to see what is on the disk. `STOP-SYSTEM` ends it.

<details>
<summary>Build it from the source code on Linux</summary>

```bash
sudo apt install -y build-essential cmake git libcurl4-openssl-dev libncurses-dev
git clone https://github.com/RetroCoreLabs/nd100x.git
cd nd100x && git submodule update --init --recursive
make release
build_release/bin/nd100x --boot=smd
```

</details>

## How it works

![The original software runs on the emulated ND-100 and its devices, and those run on your computer.](docs/images/readme/how-it-works.svg)

ND-100/CX minicomputer emulator written in C. Full CPU emulation with MMS1/MMS2 memory management, SMD, Winchester, SCSI and floppy disk controllers, HDLC networking, DAP debugger, telnet server, and a glassmorphism browser UI via WebAssembly.

## Status

Version 1.0.22 (the version in `CMakeLists.txt`; the latest tag is `v1.0.22`)

The emulator is under active development.

* Full ND-100/CX instruction set implemented (including BCD opcodes).
* All test programs validate the CPU, Memory Management and Devices.
* Boots SINTRAN L from SMD in 6-7 seconds on a modern machine.
* Optional ND-5000 on the octobus: runs ND-500 `:DOM` and `:PSEG`/`:DSEG` programs under SINTRAN (see [ND-500(0) support](docs/nd5000.md)).

### Improvements

This project continues from nd100em version 0.2.4 and includes significant enhancements:

* **Opcode Improvements**
  * Added support for missing opcodes
  * Fixed bugs in several instructions
* **Memory Management**
  * Fully re-implemented with support for MMS1 and MMS2
  * Proper TRAP generation for Page Faults and Access Violations
* **IO Subsystem**
  * Complete rewrite: now single-threaded and simplified
  * Old IO code has been removed
* **Supported IO Devices**
  * Real-Time Clock (20ms tick emulation pending for full SINTRAN compatibility)
  * Console and additional terminals (up to 11 terminals, with telnet server for remote access)
  * Floppy (PIO and DMA) for 8" and 5.25" formats
  * SMD Hard Disk (75MB, 4 units)
  * Winchester Hard Disk (ST506/8" controller, cards 3041/3038, IOX 500-507, 2 units)
  * SCSI Hard Disk (ND-3201/3204 controller with NCR-5386 chip, Micropolis 1375-ND disks, SCSI IDs 0-6)
  * SCSI Streamer (Tandberg TDC 3600, 512-byte blocks, SIMH .tap tape images)
  * Paper Tape Reader (buffer-based, BPUN file loading via CLI or Glass UI upload)
  * Paper Tape Punch (output to file and Glass UI hex/ASCII display with download)
  * Line Printer (CDC 9380, output to file and Glass UI window)
  * HDLC (High-Level Data Link Control) networking
* **Codebase Modernization**
  * Removed requirement for libconfig and the supporting .conf file. All options are now given on the command line.
  * Refactored folder structure
  * Automatic function header generation via [mkptypes](https://github.com/OrangeTide/mkptypes) (by Eric R. Smith)

### Origins

This project (nd100x) is a fork of nd100em, started in 2025 by Ronny Hansen.
It remains under the GNU General Public License (GPL v2 or later).

Based on nd100em version 0.2.4 by Per-Olof Astrom, Roger Abrahamsson, Zdravko Dimitrov, and Goran Axelsson.
The original project can be found at <https://github.com/tingox/nd100em> and <https://www.ndwiki.org/wiki/ND100_emulator_project>.

## Guides

| You want to | Read |
|---|---|
| Use the devices, the menu and the shell | [Using nd100x](docs/user-guide.md) |
| See every start option | [Command line options](docs/command-line-options.md) |
| Run ND-500 programs | [An ND-5000 beside the ND-100](docs/nd5000.md) |
| Learn SINTRAN III's commands | [SINTRAN commands](docs/SINTRAN-Commands.md) |
| Debug a program | [Debugging](docs/HOWTO_DEBUGGING.md) |
| Build it on your system | [Building](docs/HOWTO_BUILD.md) |
| Work on the source code | [Working on nd100x](docs/development.md) |

## About the ND-100

The ND-100 was a 16-bit minicomputer from **Norsk Data**, Norway's computer manufacturer, first
shipped in 1975 and sold into the early 1990s. It ran **SINTRAN III**, Norsk Data's own
operating system, and it ran a great deal of Scandinavia: universities, hospitals, banks,
shipping, the oil industry and the military. CERN bought them by the dozen. At its height Norsk
Data was the second largest company in Norway.

The architecture is worth a look on its own terms. It is a 16-bit machine with 48-bit floating
point, memory management that can be either MMS1 (four page tables, as on the NORD-10) or MMS2
(sixteen), and an instruction set compact enough that the whole CPU fits in a microcoded
processor you can read. Programs arrive as **BPUN** paper tapes, and the front panel's LOAD
button reads sector zero off a disc - both of which this emulator still implements, because
that is how the surviving software boots.

A fair number of these machines still exist and still work, and people still run them. What
does not survive is the software distribution: the tapes, the discs and the manuals are
scattered. So an emulator is how most of it gets run now, and why this one tries to be exact
about the hardware rather than approximately right.

The company is gone - it broke up in the early 1990s - but the documentation, the microcode and
the source code have been recovered in large part, and that is what the emulator is built from.
For more: <https://www.ndwiki.org/wiki/ND-100>

## Related projects

| Project | What it is |
|---|---|
| [nd500x](https://github.com/RetroCoreLabs/nd500x) | The larger ND-500, as a program of its own |
| [sintranx](https://github.com/RetroCoreLabs/sintranx) | Runs Norsk Data programs with no emulated hardware around them |
| [Software archive](https://github.com/RetroCoreLabs/norskdata-software-archive) | The original floppies, with a list of what is on each |

## Contributing and licence

See [CONTRIBUTING.md](CONTRIBUTING.md). Documentation follows the house standards: run
`python tools/check-docs.py` before opening a pull request.

Most of the code up to spring 2026 was written by hand. Since then AI tools have helped with code, tests and
documentation, and for the last two years with reading scanned manuals, ROMs and chips. [How it is made](https://retrocorelabs.github.io/about/#how-it-is-made).

GNU General Public License, version 2 or later - inherited from nd100em, see
[Origins](#origins) above. The [LICENSE](LICENSE) file holds the GPL version 2 text, which is what
the source file headers refer to.

### Rights to the disk images

- **The GPL covers the emulator source only.** The disk images in `images/` hold other people's
  software: Norsk Data's SINTRAN III, NORD TSS and ND-5000 software, 2.11BSD, and programs from
  Norsk Data disks that were preserved as files. They are not relicensed by this repository.
- **Norsk Data no longer operates, and I do not know who holds the rights to its software today.**
  The images are here so the machines can run and the software is not lost. If you hold rights and
  want an image removed, open an issue in this repository and it will be taken down.
- **The ND-100 floating-point code** in `src/cpu/float.c` comes from Ragge's simulator and is used
  with permission, as the file says.
