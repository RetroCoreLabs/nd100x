/*
 * nd100x_types.h - Native frontend types: configuration structure, printer enums.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */


/*
 * nd100x - ND100 Virtual Machine
 *
 * Copyright (c) 2025 Ronny Hansen
 *
 * This file is originated from the nd100x project and the RetroCore project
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

#ifndef ND100X_TYPES_H
#define ND100X_TYPES_H

#include <stdbool.h>
#include <stdint.h>


#include "../../machine/machine_types.h"
#include "../ndlib/ndlib_types.h"
#include "charset.h"

// Printer emulation type (--printer= option)
// clang-format off
typedef enum {
    PRINTER_TEXT,      // Simple line printer (plain ASCII)
    PRINTER_ESCP,      // Epson ESC/P interpreter
    PRINTER_LASER      // Color laser (future, not yet implemented)
} PrinterType;
// clang-format on

// Printer output format (--printformat= option)
// clang-format off
typedef enum {
    PRINT_FORMAT_TXT,  // Plain text output (.txt)
    PRINT_FORMAT_PDF   // PDF output (.pdf)
} PrintFormat;
// clang-format on

// Configuration structure
// clang-format off
typedef struct {
    BOOT_TYPE bootType;
    int bootUnit;        // Boot unit on the boot controller (--boot=smd1, --boot=scsi2; default 0)
    char *iniFile;       // --config/--ini: machine INI file (NULL = autoload <binaryname>.ini)
    bool showConfig;     // --show-config: resolve+print machine config and exit
    char *writeConfig;   // --write-config=FILE: serialize resolved config to INI and exit
    char *imageFile;
    uint32_t startAddress;
    bool disasmEnabled;
    bool verbose;
    bool bootStatus;     // "Booting from ..." line until first console output (default on; --no-boot-status)
    bool showHelp;
    bool debuggerEnabled;
    bool debuggerNoPause; /* --debugger-no-pause: the debugger listens, the CPU runs from the start */
    const char *dumpFile; // --dump: the dump of an ended program, served to a debugger
    bool dapGiven;        // --dap (its port is debuggerPort)
    int debuggerPort;
    bool smdDebug;
    bool bsdDebug;
    bool traceEnabled;
    uint64_t maxInstructions;
    bool breakpointEnabled;
    uint32_t breakpointAddr;
    int ringDumpSize;
    bool textStartSet;
    uint32_t textStart;
    bool overlayDeposit;
    char *printDir;      // Output directory for print jobs (default: ./prints/)
    char *tapeDir;       // Output directory for punched tape (default: ./tapes/)
    char *tapeFile;      // Input file for paper tape reader
    char *smdFile[4];    // SMD disk image files (--smd0 through --smd3)
    char *wdFile[2];     // Winchester disk image files (--wd0, --wd1). Two units:
                         // ND-11.015.01 sec 3.1, unit is one control-word bit.
    bool wdEnabled;      // add the Winchester card at all (opt-in: it shares
                         // IOX 500-507 with the CDC system disc)
    // Ethernet II controller (--eth0=SPEC, INI [controller.eth.0] net = SPEC).
    // Opt-in; SPEC names the host network backend (udp[:group:port], tcp:..., none).
    char *ethSpec;
    bool ethEnabled;
    int ethBank;        // --eth0-bank / [controller.eth.0] bank: 7J/9J strap, multiple of 4; 0 = 16
    char *ethTraceFile; // --eth0-trace / [controller.eth.0] trace: differential trace file
    // SCSI targets (--scsi0 through --scsi6), indexed by SCSI ID.
    // ID 7 is the ND-3201/3204 controller itself and is never a target.
    bool scsiEnabled;            // true if any --scsiN was given
    bool scsiDebug;              // --scsi-debug
    char *scsiFile[SCSI_MAX_UNITS];
    SCSIUnitType scsiType[SCSI_MAX_UNITS];
    bool telnetEnabled;  // --telnet flag
    int telnetPort;      // Default: 9000
    bool telnetConsole;  // --telnet-console: the console and terminals 5-7 over telnet too
    // CLI memory watchpoints (--watch). Run at full native speed (no DAP needed).
    #define MAX_CLI_WATCHPOINTS 32
    int watchCount;
    struct {
        bool isPhysical;     // true = physical address (--watch=phys:ADDR)
        uint32_t address;
        int type;            // WatchpointType: 1=read, 2=write, 3=readwrite
    } watch[MAX_CLI_WATCHPOINTS];
    int watchSkip;           // --watch-skip N: ignore first N watchpoint hits before halting
    int watchMinValue;       // --watch-min-value V: WRITE watchpoint triggers only if value >= V
    bool pipeMode;       // --pipe: read keyboard from stdin (automation over pipes). Desktop only.
    int mmsType;         // --mms1/--mms2/--mms=N: 1=MMS1 (NORD-10/4 page tables), 2=MMS2 (16 PT, default)
    char *drumFile;      // --drum: NORD TSS swapping-drum image file (@ IOX 540)
    char *cdcFile;       // --cdc:  NORD TSS CDC cartridge system-disc image (@ IOX 500-507)
    // --cputype=TYPE: selected CPU model name (e.g. "ND120CX"). NULL = keep the
    // built-in default. Applied to CurrentCPUType in nd100x.c BEFORE machine_init
    // (Setup_Instructions reads CurrentCPUType to gate VERSN / ND-110 opcodes).
    char *cpuType;
    // --memory=MB / .ini memory=MB: installed main memory in megabytes (1..16,
    // default 4). Applied to ND_Memsize (= MB * 524288 words) BEFORE machine_init.
    // memorySet records whether the CLI flag was given, so the .ini value only
    // applies when the flag was not (CLI wins, mirroring drum/cdc/telnet).
    int  memoryMB;
    bool memorySet;
    // --fpp=32|48 / .ini [machine] fpp=: which floating point unit is installed
    // (the 32-bit single-precision FPP was a factory option, independent of the
    // CPU model). Applied to CurrentFPPType in nd100x.c; fppSet records whether
    // the CLI flag was given, so the .ini value only applies when it was not
    // (CLI wins, mirroring --memory).
    int  fppBits;
    bool fppSet;
    // --mms=1|2 / --mms1 / --mms2 / .ini [machine] mms=: mmsSet records whether a
    // CLI flag was given, so the .ini value only applies when it was not.
    bool mmsSet;
    // --rtc=ticks|wall / .ini [machine] rtc=: RTC time base. true = one pulse
    // per 20 ms of host wall-clock time (default); false = one clock pulse per
    // 10550 executed instructions (deterministic). Applied via RTC_SetWallClockMode
    // in nd100x.c; rtcSet records whether the CLI flag was given, so the .ini
    // value only applies when it was not (CLI wins, mirroring --fpp).
    bool rtcWall;
    bool rtcSet;
    // Operator's-panel switch register preset (--opr). On real ND-100 this is the
    // 16 front-panel data switches read by "TRA OPR"; nd100x has no physical panel,
    // so this presets gReg->reg_OPR. NORD TSS reads it at cold start: 131313 (octal)
    // creates the SYSTEM user (SINIT), 111111 = verbose disc-error diagnostics, and
    // on NORD-10 the low 15 bits select a memory word shown in the LEV4 display.
    bool oprSet;         // --opr given: preset the panel switch register
    uint16_t opr;        // --opr=OCTAL value (see docs/TSS-CONTROL-PANEL-SWITCHES.md)
    PrinterType printerType;   // --printer= option (default: PRINTER_TEXT)
    PrintFormat printFormat;    // --printformat= option (default: PRINT_FORMAT_TXT)
    CharsetVariant charset;       // --charset= option: local-console national 7-bit charset (default: CHARSET_OFF)
    int consoleLf;                // --console-lf= option: -1 not given, 0 = LF typed becomes CR (default), 1 = LF passed as 012
    // HDLC configuration (up to 4 devices, thumbwheels 1-4)
    #define MAX_HDLC_DEVICES 4
    int hdlcCount;                           // Number of configured HDLC devices
    struct {
        int deviceNum;       // Thumbwheel number (1-4)
        bool isServer;       // true = server (listen), false = client (connect)
        bool isSerial;       // true = host serial port (--hdlc=N:serial:DEVICE[:BAUD])
        char *address;       // IP/hostname for client mode, device for serial (NULL for server)
        int port;            // TCP port
        int baud;            // serial line speed (serial mode only)
    } hdlc[MAX_HDLC_DEVICES];
    // Interactive shell mode (--monitor / --shell)
    bool shellEnabled;       // --monitor or --shell: enable interactive shell mode
    char *nd100Root;         // --nd100-root: directory containing BPUN/PROG files (default: current dir)
    char *scriptPath;        // --script: path to script file with shell commands
    int consoleRadix;        // --radix: the radix the shell prints numbers in (nd_radix, default octal)
    char *logSpec;           // --log=SPEC: per-category log levels, applied after the .ini [runtime] log key
    bool traceNd110;         // --trace-nd110[=FILE]: ND-110-only opcode trace
    char *traceNd110File;    // its output file; NULL = stdout
    bool traceFloat;         // --trace-float[=FILE]: one log line per float instruction
    char *monLogFile;        // --mon-log=FILE / [runtime] mon_log: the monitor-call log of shell mode
    char *traceFloatFile;    // its output file; NULL = stdout
    long ringAtPf;           // --ring-at-pf=N: dump the instruction ring at the N'th page fault; -1 = not given
    long ringAtClpt;         // --ring-at-clpt=N: same at the N'th CLPT; -1 = not given
    char *recordCode;        // --record-code=FILE / [runtime] record_code; NULL = off
    char *recordWrites;      // --record-writes=RANGES[,LOG] / [runtime] record_writes; NULL = off
} Config;
// clang-format on

/**
 * @brief Set every field of the configuration structure to its default value
 *        (no boot type, unit 0, no image, port 4711, ticks RTC, and so on).
 * @param config Configuration to fill; NULL is ignored.
 */
void config_init(Config *);

/**
 * @brief Parse the nd100x command line with getopt_long and fill the
 *        configuration structure from the short and long options.
 * @param config Configuration to fill.
 * @param argc Argument count as passed to main().
 * @param argv Argument vector as passed to main().
 * @return true when every option parsed, false on a bad or unknown option
 *         (an error message is printed to stderr).
 */
bool config_parse_command_line(Config *, int, char *[]);

/**
 * @brief Print the version line, usage line and the full option list to stdout.
 * @param progName Program name to show in the usage line (argv[0]).
 */
void config_print_help(const char *);

/**
 * @brief Run the ncurses floppy database browser: download the catalog from the
 *        floppy database, let the user search, inspect and mount an image, then
 *        free the catalog and shut libcurl down.
 * @return 0 when the browser exited normally, -1 when the catalog could not be
 *         loaded.
 */
int show_floppy_menu(void);

/**
 * @brief Seed the PRNG, reset the resource-usage counters, install the signal
 *        handlers and put the host terminal into unbuffered cbreak mode.
 */
void initialize(void);

/**
 * @brief Shut the emulated machine down and restore the host terminal mode.
 */
void nd100x_cleanup(void);

#endif // CONFIG_H
