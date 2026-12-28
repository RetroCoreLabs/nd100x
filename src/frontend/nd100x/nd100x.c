/*
 * nd100x.c - Native frontend main: startup, signals, pipe control and statistics.
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Copyright (c) 2006 Per-Olof Astrom
 * Copyright (c) 2006-2008 Roger Abrahamsson
 * Copyright (c) 2008 Zdravko
 * Copyright (c) 2025 Ronny Hansen
 *
 * This file is originated from the nd100em project.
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

#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <errno.h>
#include <signal.h> // For signal / sigaction
#include <string.h> // For memset
#include <ctype.h>  // tolower
#include <limits.h>
#include <time.h> // for time()

#include <fcntl.h>
#include <sys/stat.h>
#include <pthread.h>

#ifdef _WIN32
#include <windows.h> /* Sleep, GetProcessTimes, CreateDirectoryA */
#include <direct.h>  /* _mkdir */
#define ND_MKDIR(p) _mkdir(p)
#else
#include <termios.h>
#include <unistd.h>
#include <poll.h>
#include <sys/resource.h> /* getrusage, struct rusage */
#include <sys/time.h>     /* struct timeval */
#define ND_MKDIR(p) mkdir((p), 0755)
#endif


#include "../ndlib/ndlib_types.h"
#include "../ndlib/ndlib_protos.h"
#include "../ndlib/floppydb.h" /* catalog dbmount/dblist over the --pipe control channel */

#include "../machine/machine_types.h"
#include "../machine/machine_protos.h"
#include "../machine/machine_config.h"
#include "../machine/machine_config_apply.h"
#include "../../cpu/cpu_types.h" // MMSType enum + extern mmsType (for --mms1/--mms2)
#include "../../cpu/cpu_recorder.h" // --record-code / --record-writes
#include "../../cpu/cpu_model.h" // CpuModel_FromName / _DisplayName (was two static tables here)
#include "devices_types.h"
#include "../../devices/devices_protos.h"

#ifdef WITH_DEBUGGER
void debugger_stop_thread(void);
#endif
/* Gives the CPU the debugger functions it calls (src/debugger/debugger.c, CpuDebuggerHooks). */
void debugger_install(void);

#include "nd100x_types.h"
#include "nd100x_protos.h"
#include "keyboard.h"
#include "vscreen.h"

#include "../../devices/papertape/device_paper_tape.h"
#include "../../devices/papertapewriter/device_paper_tape_writer.h"
#include "../../ndlib/printjob.h"

#include "screenmenu.h"
#include "bootstatus.h"
#include "nd100x_shell.h"
#include "nd100x_ndmon.h"
#include "nd100_run.h"
#ifdef ND100X_WITH_NDMON
#include "nd100_dump_load.h" /* --dump */
#ifdef WITH_DEBUGGER
#include "../../debugger/debugger.h"
#endif
#endif

#if !defined(__EMSCRIPTEN__)
#include "../../ndlib/telnetserver.h"

#endif

// dont include debugger.h here, it will cause other problems, but we define the function here
void debugger_kbd_input(char c);

#ifndef _WIN32
struct rusage *used;
#endif

static double usertime;
static double systemtime;
static double totaltime;
Config config;

// Resolved machine configuration, populated when --config is given.
// When active, initialize() builds the machine from this model instead of the
// legacy per-flag path.
static MachineConfig machine_config;
static bool use_machine_config = false;

// Map a config controller type to the boot enum.
static BOOT_TYPE boot_type_for_ctrl(CtrlType t)
{
    switch (t)
    {
    case CTRL_SMD:
        return BOOT_SMD;
    case CTRL_FLOPPY:
        return BOOT_FLOPPY;
    case CTRL_WINCHESTER:
        return BOOT_WINCHESTER;
    case CTRL_SCSI:
        return BOOT_SCSI;
    default:
        return BOOT_NONE;
    }
}


#if !defined(__EMSCRIPTEN__)
static TelnetServer *telnet_server = NULL;

// Carrier callback for telnet connect/disconnect
static void set_terminal_carrier(Device *dev, bool missing)
{
    if (!dev)
    {
        return;
    }
    // The carrier bits (input AND output status) and the wake-up space live in the device.
    terminal_set_carrier(dev, missing);
}
#endif

#if !defined(__EMSCRIPTEN__) && !defined(__riscv)
// --pipe control channel. A line on stdin framed as 0xFF <command> \n is a CONTROL command, not a
// keystroke (0xFF never occurs in ND keyboard input). Lets an automation driver hot-swap floppies
// mid-run - the "operator inserts the next install disk" step. Results go to stderr with a
// [pipe-control] prefix so the driver can confirm them. Commands:
//    mount <unit> <path>   - eject unit (0-2) and mount <path> (spaces allowed)
//    eject <unit>          - eject unit
static bool s_ctrl_active = false;
static char s_ctrl_buf[512];
static int s_ctrl_len = 0;

static void pipe_handle_control(const char *cmd)
{
    int unit = -1;
    char arg[400];
    if (sscanf(cmd, "mount %d %399[^\n]", &unit, arg) == 2)
    {
        // mount <unit> <local-path> : hot-swap a LOCAL floppy image.
        int rc = machine_floppy_swap(unit, arg);
        fprintf(stderr, "[pipe-control] mount %d '%s' -> %s\n", unit, arg,
                rc == 0 ? "ok" : (rc == -2 ? "FILE NOT FOUND" : "BAD UNIT"));
    }
    else if (sscanf(cmd, "eject %d", &unit) == 1)
    {
        int rc = machine_floppy_swap(unit, NULL);
        fprintf(stderr, "[pipe-control] eject %d -> %s\n", unit, rc == 0 ? "ok" : "BAD UNIT");
    }
    else if (sscanf(cmd, "dbmount %d %399[^\n]", &unit, arg) == 2)
    {
        // dbmount <unit> <md5:hash|dir:name|token> : mount straight from the online
        // catalog (fetches the image through download.c: WinHTTP on Windows,
        // libcurl elsewhere; resolves either way).
        int rc = machine_floppy_mount_catalog(unit, arg);
        const char *msg = (rc == 0)    ? "ok"
                          : (rc == -1) ? "BAD UNIT"
                          : (rc == -2) ? "NOT FOUND"
                          : (rc == -3) ? "NO CATALOG"
                                       : "MOUNT FAILED (download failed? offline?)";
        fprintf(stderr, "[pipe-control] dbmount %d '%s' -> %s\n", unit, arg, msg);
    }
    else if (sscanf(cmd, "dblist %399[^\n]", arg) == 1)
    {
        // dblist <md5:hash|dir:name|token> : resolve and list catalog matches without
        // mounting (so a driver can disambiguate before choosing an md5).
        if (floppydb_count() == 0)
        {
            floppydb_load(false);
        }
        const FloppyDbEntry *hits[32];
        int n = 0;
        if (strncasecmp(arg, "md5:", 4) == 0)
        {
            const FloppyDbEntry *e = floppydb_find_md5(arg + 4);
            if (e)
            {
                hits[0] = e;
                n = 1;
            }
        }
        else
        {
            const char *name = (strncasecmp(arg, "dir:", 4) == 0) ? arg + 4 : arg;
            n = floppydb_find_directory(name, hits, 32);
        }
        fprintf(stderr, "[pipe-control] dblist '%s' -> %d match%s\n", arg, n, n == 1 ? "" : "es");
        int show = (n < 32) ? n : 32;
        for (int i = 0; i < show; i++)
        {
            fprintf(stderr, "    - name='%s' dir='%s' size=%ld pages type=%s md5=%s\n",
                    hits[i]->name, hits[i]->directory_name, hits[i]->filesystem_pages,
                    hits[i]->is_smd ? "SMD" : "FLOPPY", hits[i]->md5);
        }
    }
    else
    {
        fprintf(stderr, "[pipe-control] unknown command: '%s'\n", cmd);
    }
    fflush(stderr);
}

// Feed one raw input byte to the control-line state machine. Returns true if the byte was consumed
// as part of a control line (the caller must then NOT forward it to the emulated terminal).
static bool pipe_control_feed(char ch)
{
    if (!s_ctrl_active)
    {
        if ((unsigned char)ch == 0xFF)
        {
            s_ctrl_active = true;
            s_ctrl_len = 0;
            return true;
        }
        return false;
    }
    if (ch == '\r' || ch == '\n')
    {
        s_ctrl_buf[s_ctrl_len] = '\0';
        pipe_handle_control(s_ctrl_buf);
        s_ctrl_active = false;
    }
    else if (s_ctrl_len < (int)sizeof(s_ctrl_buf) - 1)
    {
        s_ctrl_buf[s_ctrl_len++] = ch;
    }
    return true;
}
#endif

#ifndef _WIN32
// SA_RESETHAND has put the default action back, so raising the signal again ends the run the
// way the crash would have, after the terminal is restored.
static void handle_crash(int sig)
{
    ndlib_unsetcbreak();
    raise(sig);
}
#endif

// A signal asks for the end (the terminal is gone: SIGHUP; Ctrl-C: SIGINT; SIGTERM). The handlers
// only set these; the run loops and the shell's read of its next line end, and with them the
// session, in order, in main. 1, not the signal's number: ND100_RUN_STOP_DUMP is another value of
// a run's stop flag.
static volatile int s_hangup = 0;
static volatile sig_atomic_t s_caught_signal = 0; // SIGINT or SIGTERM, for the message; 0: none

#ifndef _WIN32
static void handle_hangup(int sig)
{
    (void)sig;
    s_hangup = 1;
}
#endif

static void handle_sigint(int sig)
{
    s_caught_signal = sig;
    s_hangup = 1;
#ifdef _WIN32
    (void)signal(sig, handle_sigint); // the C runtime puts the default back at each signal
#endif
}

static void register_signals(void)
{
#ifdef _WIN32
    // Windows signal handling
    signal(SIGINT, handle_sigint);
    signal(SIGTERM, handle_sigint);
#else
    // POSIX signal handling using sigaction
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa)); // Initialize the structure
    sa.sa_handler = handle_sigint;
    sigemptyset(&sa.sa_mask);
    // No SA_RESTART: the shell's read of its next line ends too, as for SIGHUP below.

    if (sigaction(SIGINT, &sa, NULL) == -1)
    {
        perror("sigaction");
        exit(1);
    }
    if (sigaction(SIGTERM, &sa, NULL) == -1)
    {
        perror("sigaction");
        exit(1);
    }
    // A closed terminal. Not SA_RESTART: the shell's read of its next line ends too.
    struct sigaction hup;
    memset(&hup, 0, sizeof(hup));
    hup.sa_handler = handle_hangup;
    (void)sigaction(SIGHUP, &hup, NULL);

    // A crash: the host terminal is put back from raw mode (the program's typed characters
    // are echoed by the emulated system, not by the host), then the signal does what it does
    // by default, so the crash is still reported and a core still written.
    struct sigaction crash;
    memset(&crash, 0, sizeof(crash));
    crash.sa_handler = handle_crash;
    sigemptyset(&crash.sa_mask);
    crash.sa_flags = SA_RESETHAND;
    (void)sigaction(SIGSEGV, &crash, NULL);
    (void)sigaction(SIGBUS, &crash, NULL);
    (void)sigaction(SIGFPE, &crash, NULL);
    (void)sigaction(SIGILL, &crash, NULL);
    (void)sigaction(SIGABRT, &crash, NULL); // abort(): no ordered end, the heap may be broken
    (void)sigaction(SIGQUIT, &crash, NULL);
#endif
}

static void dump_stats(void)
{
#ifdef _WIN32
    FILETIME creation, exit, kernel, user;
    if (GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user))
    {
        ULARGE_INTEGER u, k;
        u.LowPart = user.dwLowDateTime;
        u.HighPart = user.dwHighDateTime;
        k.LowPart = kernel.dwLowDateTime;
        k.HighPart = kernel.dwHighDateTime;
        /* FILETIME is in 100ns units. */
        usertime = (double)u.QuadPart / 10000000.0;
        systemtime = (double)k.QuadPart / 10000000.0;
    }
    else
    {
        usertime = systemtime = 0.0;
    }
#else
    getrusage(RUSAGE_SELF, used); /* Read how much resources we used */
    usertime = used->ru_utime.tv_sec + ((float)used->ru_utime.tv_usec / 1000000);
    systemtime = used->ru_stime.tv_sec + ((float)used->ru_stime.tv_usec / 1000000);
#endif
    totaltime = (float)usertime + (float)systemtime;

    printf("Number of instructions run: %llu, time used: %f\n", (unsigned long long)g_instr_counter,
           totaltime);
    printf("usertime: %f  systemtime: %f\n", usertime, systemtime);
    if (g_instr_counter > 0)
    {
        printf("Current cpu cycle time is:%f microsecs\n",
               (totaltime / ((double)g_instr_counter / 1000000.0)));
    }
}

// Apply a --cputype=TYPE override to CurrentCPUType. MUST run BEFORE machine_init
// (-> cpu_init -> Setup_Instructions), which reads CurrentCPUType to decide which
// opcodes to install (VERSN, the ND-110-only privileged instructions, RTNSIM on
// ND110PCX). An unknown name is a hard, clearly-reported error (exit 1) rather than
// a silent fall-back to the default model.
static void apply_cputype_override(const char *name)
{
    if (!name)
    {
        return;
    }
    CpuType t;
    if (!cpumodel_from_name(name, &t))
    {
        fprintf(stderr,
                "Invalid --cputype '%s'. Valid values: ND1, ND4, ND10, ND100, ND100CE, "
                "ND100CX, ND110, ND110CE, ND110CX, ND110PCX, ND120CX\n",
                name);
        exit(1);
    }
    g_current_cpu_type = t;
}

/// @brief Initialize the emulator. Add devices and load program

/* The idle-sleep count this kind of boot gets when neither --idle-count nor
 * [runtime] idle_count set one. A disc boots an operating system, whose level 0 is
 * its idle loop, so it may sleep early. A floppy or a directly loaded program is
 * normally a stand-alone program that works on level 0, so it must not. See
 * cpu_idle_set_boot_default() in src/cpu/cpu.c. */
static void set_default_idle_for_boot(BOOT_TYPE type)
{
    switch (type)
    {
    case BOOT_SMD:
    case BOOT_SCSI:
    case BOOT_WINCHESTER:
    case BOOT_CDC:
        cpu_idle_set_boot_default(CPU_IDLE_COUNT_DISC);
        break;
    case BOOT_FLOPPY:
    case BOOT_BPUN:
    case BOOT_BP:
    case BOOT_AOUT:
    case BOOT_PROG:
    case BOOT_TAPE:
    case BOOT_NONE:
    default:
        cpu_idle_set_boot_default(CPU_IDLE_COUNT_DIRECT);
        break;
    }
}

/* Run by nd100_run_machine_start after the settings are in force and before machine_init.
 * The .ini's CPU model, FPP width and RTC base go in here, BEFORE machine_init -
 * Setup_Instructions() reads CurrentCPUType to decide which opcode groups exist, so a model
 * chosen after it would never reach the guest. Then the boot banner (not [INFO]-prefixed),
 * printed before the first device is created inside machine_init: the resolved CPU and the
 * installed ND_Memsize (16-bit WORDS; words*2/1MiB is the Mbyte figure CONFIGURATION reports). */
static void machine_before_init(void *context)
{
    (void)context;
    if (use_machine_config)
    {
        MachineConfigApplyOpts mc_opts;
        mc_opts.fpp_already_set = config.fppSet ? 1 : 0;
        mc_opts.rtc_already_set = config.rtcSet ? 1 : 0;
        mc_opts.mms_already_set = config.mmsSet ? 1 : 0;
        mc_apply_cpu(&machine_config, &mc_opts);
    }

    if (config.verbose)
    {
        printf("CPU: %s   Memory: %.3f Mbytes (%u words)\n", cpumodel_display_name(g_current_cpu_type),
               (double)g_nd_memsize * 2.0 / (1024.0 * 1024.0), (unsigned)g_nd_memsize);
    }
}

// Change how stdout is buffered (_IONBF or _IOLBF) without losing text already printed.
// C11 7.21.5.6 allows setvbuf() only before any other operation on the stream. musl (the RISC-V
// build) drops the text still in the buffer when stdout is a file or a pipe; measured under QEMU:
// the "CPU: ..." line of -v was lost. So the text is written out first.
static void stdout_set_buffering(int mode)
{
    // Results not used: if either call fails the output goes on with the old buffering.
    (void)fflush(stdout);
    (void)setvbuf(stdout, NULL, mode, 0);
}

void initialize(void)
{
    srand(time(NULL)); /* Generate PRNG Seed */
#ifndef _WIN32
    static struct rusage s_used; /* Perf counter stuff */
    memset(&s_used, 0, sizeof(s_used));
    used = &s_used;
#endif


    register_signals();

#if !defined(__EMSCRIPTEN__) && !defined(__riscv)
    // --pipe: automation mode. Keyboard comes from a redirected stdin (a parent process / driver)
    // instead of the interactive console, and stdout is UNBUFFERED so an expect-style driver sees the
    // emulated terminal output as it is produced. Desktop only - WASM drives I/O from the browser and
    // the RISC-V target has no host console/pipe, so the whole block is compiled out there.
    if (config.pipeMode)
    {
        kbd_set_pipe_mode(true);
        stdout_set_buffering(_IONBF);
    }
#endif

    if (g_disasm)
    {
        disasm_init();
    }

    // The machine: CPU model, memory size, paging system, FPP width and RTC time base, then
    // machine_init (drive tables, CPU, devices). One library call, nd100_run_machine_start
    // (src/ndmon/nd100_run.c), so sintranx sets a machine up exactly as this does.
    //
    // With no --cputype the model is ND-100/CX - the identity the (hardcoded) VERSN path
    // reports and what TPE/CONFIGURATION prints; ND-100/CX and ND1 register the SAME
    // instruction set (only the ND110* models gate extra opcodes). An unknown --cputype is a
    // hard error (exit 1), never a fall-back. --memory was range-checked by the option parsers.
    // The FPP width is a separate factory option from the model; --fpp and --rtc win over the
    // .ini keys (applied in the before_init hook only when the option was not given).
    Nd100MachineSettings ms;
    nd100_run_machine_defaults(&ms);
    if (config.cpuType != NULL)
    {
        apply_cputype_override(config.cpuType);
        ms.cpu_type = g_current_cpu_type;
    }
    ms.memory_mb = config.memoryMB;
    ms.mms_type = (config.mmsType == 1) ? 1 : 2;
    ms.fpp_bits = (config.fppBits == 32) ? 32 : 48;
    ms.rtc_wall = config.rtcWall;
    ms.debugger_enabled = config.debuggerEnabled;
    ms.debugger_port = config.debuggerPort;
    ms.before_init = machine_before_init;
    ms.before_init_context = NULL;
    char why[256];
    debugger_install();
    if (nd100_run_machine_start(&ms, why, sizeof why) != 0)
    {
        fprintf(stderr, "nd100x: machine initialisation failed: %s\n", why);
        exit(1);
    }

    // Add the NORD TSS CDC cartridge system disc @ IOX 500-507 ONLY when a --cdc image
    // (or the .ini cdc= key) was given, so the 500 slot stays empty otherwise (it never
    // pre-empts a future Winchester). The backing file MUST be set before CreateCdcDevice
    // runs, hence the setter call immediately before AddDevice.
    if (config.cdcFile)
    {
        cdc_set_backing_file(config.cdcFile);
        devmgr_add_device(DEVICE_TYPE_CDC, 0);
    }

    // Add the NORD TSS swapping drum @ IOX 540-547 ONLY when a --drum image (or the .ini
    // drum= key) was given - gated exactly like the CDC above. Default boot installs no
    // drum, so the empty 540 slot no longer trips the device probe's "No identcode found
    // on level 11D ... Device number 000540B" error. Backing file set before AddDevice.
    if (config.drumFile)
    {
        drum_set_backing_file(config.drumFile);
        devmgr_add_device(DEVICE_TYPE_DRUM, 0);
    }

    if (use_machine_config)
    {
        // INI-driven machine setup (from --config). Adds terminals, disc
        // controllers, HDLC and CPU type from the resolved MachineConfig.
        // Devices only. The CPU/FPP/RTC half ran before machine_init() - see
        // the call above the boot banner and the note in machine_config_apply.h.
        mc_apply_devices(&machine_config);
    }
    else
    {
        //     {0340, 044, 044, "TERMINAL 5/ TET12"},
        devmgr_add_device(DEVICE_TYPE_TERMINAL, 5);

        // {0350, 045, 045, "TERMINAL 6/ TET11"},
        devmgr_add_device(DEVICE_TYPE_TERMINAL, 6);

        // {0360, 046, 046, "TERMINAL 7/ TET10"},
        devmgr_add_device(DEVICE_TYPE_TERMINAL, 7);

        // {0370, 047, 047, "TERMINAL 8/ TET9"},
        devmgr_add_device(DEVICE_TYPE_TERMINAL, 8);

        // {01300, 050, 060, "TERMINAL 9"},
        devmgr_add_device(DEVICE_TYPE_TERMINAL, 9);

        // {01310, 051, 061, "TERMINAL 10"},
        devmgr_add_device(DEVICE_TYPE_TERMINAL, 10);

        // {01320, 052, 062, "TERMINAL 11"},
        devmgr_add_device(DEVICE_TYPE_TERMINAL, 11);

        // Mount explicitly specified SMD images before program_load
        // (autoMountDrives will skip already-mounted units)
        for (int i = 0; i < 4; i++)
        {
            if (config.smdFile[i])
            {
                machine_mount_smd(config.smdFile[i], i);
            }
        }

        // Winchester (ST506 / 8 inch, cards 3041/3038). Opt-in via --wd0/--wd1:
        // the card answers IOX 500-507, the same address block as the CDC
        // system disc, so adding it unconditionally would change the IOX map
        // of every existing machine configuration.
        // Ethernet II controller (68000 card). Opt-in via --eth0.
        if (config.ethEnabled)
        {
            FILE *eth_trace = NULL;
            if (config.ethTraceFile)
            {
                eth_trace = fopen(config.ethTraceFile, "w");
                if (!eth_trace)
                {
                    fprintf(stderr, "--eth0-trace: cannot open '%s'\n", config.ethTraceFile);
                }
            }
            if (!devmgr_add_ethernet_device(0, config.ethBank, eth_trace, config.ethSpec))
            {
                fprintf(stderr, "--eth0: the card or its network could not be set up\n");
            }
        }

        if (config.wdEnabled)
        {
            devmgr_add_device(DEVICE_TYPE_DISC_WINCHESTER, 0);
            for (int i = 0; i < 2; i++)
            {
                if (config.wdFile[i])
                {
                    machine_mount_winchester(config.wdFile[i], i);
                }
            }
        }

        // Add the ND-3201/3204 SCSI controller only if a --scsiN target was given.
        // It is opt-in: adding the card unconditionally would change the IOX map and
        // the SINTRAN device scan of every existing machine configuration.
        if (config.scsiEnabled)
        {
            for (int i = 0; i < SCSI_MAX_UNITS; i++)
            {
                if (config.scsiFile[i])
                {
                    machine_mount_scsi(config.scsiFile[i], i);
                }
            }
            // Thumbwheel 0 -> IOX 0144300, ident 0140440, logical device 2202.
            devmgr_add_scsi_device_with_config(0, config.scsiType);
        }
    }

    if (config.bootType == BOOT_NONE)
    {
        set_default_idle_for_boot(config.bootType);
        /* "[boot] device = none": power on with nothing loaded, CPU at 0.
         * Only reachable with a config file - without one the CLI already
         * refused for want of a boot type. */
        LOG(LOG_CAT_MACHINE, LOG_INFO, "No boot drive configured - nothing loaded, starting at 0\n");
        g_start_addr = 0;
    }
    else
    {
        set_default_idle_for_boot(config.bootType);
        int load_rc = machine_program_load(config.bootType, config.bootUnit, config.imageFile,
                                           config.verbose, (uint16_t)config.textStart,
                                           config.overlayDeposit);
        // Same exit codes the library used to produce itself (1 = load, 10 = boot).
        if (load_rc == PROGRAM_LOAD_ERR_LOAD)
        {
            exit(1);
        }
        if (load_rc == PROGRAM_LOAD_ERR_BOOT)
        {
            exit(10);
        }
    }
    gPC = g_start_addr;

    // An explicit --start / config `start=` overrides the entry that
    // program_load() derived from the image. Needed for e.g. NORD TSS, whose
    // BPUN carries no usable autostart cell, so it must be entered at its real
    // cold-start rather than at address 0.
    if (config.startAddress != 0)
    {
        g_start_addr = (uint16_t)config.startAddress;
        gPC = g_start_addr;
    }

    // --opr: preset the operator's-panel switch register (what "TRA OPR" returns).
    // Real ND-100 reads the 16 front-panel data switches here; nd100x has none, so
    // we inject the value. MUST run AFTER program_load()/cpu_reset() (cpu_reset does
    // memset(gReg,0,...), which would otherwise wipe it). NORD TSS reads this at its
    // cold start: 131313 (octal) triggers SINIT -> create the SYSTEM user. Also live-
    // editable at run time via the F12 menu (Control Panel Switches). See
    // docs/TSS-CONTROL-PANEL-SWITCHES.md.
    if (config.oprSet && ND100_CPU->is_set_up)
    {
        gOPR = config.opr;
    }

    /* Direct input/output enabled */
    ndlib_setcbreak();
    stdout_set_buffering(_IONBF);
}


void nd100x_cleanup(void)
{
    /* The recorder's files are written here at an ordered end (also after Ctrl-C, SIGTERM and
     * SIGHUP, which end the run in order); an exit() elsewhere writes them through atexit. */
    (void)recorder_finish();
    machine_cleanup();
    ndlib_unsetcbreak();
}


// =========================================================
// VScreen (virtual terminal switching) state
// =========================================================
static VScreen screens[VSCREEN_MAX];
static int screen_count = 0;
static int active_screen = 0;
static MenuState menu_state;

// =========================================================
// Log VScreen state
// =========================================================
static int log_screen_index = -1;
static pthread_mutex_t log_screen_mutex = PTHREAD_MUTEX_INITIALIZER;

// =========================================================
// Printer output state (managed by PrintJob in ndlib)
// =========================================================
static PrintJob *print_job = NULL;

// =========================================================
// Paper tape writer file output state
//
// Single-threaded: tapeWriterJobNumber increments per flush.
// Tape data is accumulated in the device's own buffer and
// flushed to a .bpun file on timeout or shutdown.
// =========================================================
static int tape_writer_job_number = 0;
#define TAPE_WRITER_JOB_TIMEOUT 5 // seconds of silence = end of tape job

// Helper: ensure directory exists (mkdir -p equivalent for one level)
static void ensure_directory(const char *path)
{
    if (ND_MKDIR(path) != 0 && errno != EEXIST)
    {
        fprintf(stderr, "Failed to create directory: %s\n", path);
    }
}

// Get the effective tape directory
static const char *get_tape_dir(void)
{
    return config.tapeDir ? config.tapeDir : "./tapes";
}


// Boot device as shown on the "Booting from ..." line, e.g. "CDC disc (cdc.img)".
// Uses the resolved config (CLI and .ini already merged).
static void boot_status_describe(char *buf, size_t len)
{
    const char *img = config.imageFile;
    int unit = config.bootUnit;

    switch (config.bootType)
    {
    case BOOT_CDC:
        snprintf(buf, len, "CDC disc (%s)", config.cdcFile ? config.cdcFile : "?");
        break;
    case BOOT_SMD:
        if (!img && unit >= 0 && unit < 4)
        {
            img = config.smdFile[unit];
        }
        if (img)
        {
            snprintf(buf, len, "SMD unit %d (%s)", unit, img);
        }
        else
        {
            snprintf(buf, len, "SMD unit %d", unit);
        }
        break;
    case BOOT_SCSI:
        snprintf(buf, len, "SCSI ID %d", unit);
        break;
    case BOOT_WINCHESTER:
        snprintf(buf, len, "Winchester unit %d", unit);
        break;
    case BOOT_FLOPPY:
        snprintf(buf, len, "floppy (%s)", img ? img : "?");
        break;
    case BOOT_BPUN:
        snprintf(buf, len, "BPUN tape (%s)", img ? img : "?");
        break;
    case BOOT_TAPE:
        snprintf(buf, len, "paper tape (%s)", img ? img : "?");
        break;
    case BOOT_AOUT:
        snprintf(buf, len, "a.out (%s)", img ? img : "?");
        break;
    case BOOT_NONE:
        snprintf(buf, len, "nothing (CPU at 0)");
        break;
    default:
        snprintf(buf, len, "%s", img ? img : "?");
        break;
    }
}

// Shell mode: ndmonlib writes a program's terminal bytes here (nd100x_ndmon.h). The console
// terminal's output callback is read on every byte, so the telnet server's wrapper, set up
// after the screens, is used as well.
static bool s_ndmon_at_line_start = true; // the last byte written ended a line
static void ndmon_console_write(void *ctx, int ch)
{
    Device *dev = (Device *)ctx;
    if (dev && dev->charCallbacks.outputFunc)
    {
        s_ndmon_at_line_start = ((ch & 0177) == '\n' || ((ch & 0177) == '\r' && s_ndmon_at_line_start));
        dev->charCallbacks.outputFunc(dev, (char)ch);
    }
}

// Shell mode's terminal input: ndmonlib does what SINTRAN's terminal driver does - it takes a
// byte from the console terminal card when the card has one. Input status IOX 302 bit 3 "data is
// available"; IOX 300 reads the byte and clears that bit (devices/terminal/device_terminal.c,
// ND-06.016.01 B.1). Keyboard, --pipe and telnet bytes reach the card through its input queue as
// they do under SINTRAN, with its line time and its parity bit: the card's default control word
// (8 data bits) sets bit 7 for even parity, the bytes SINTRAN III gave a program for "QWE"
// (321B, 327B, 305B; NDInsight MON 1B YAML, nd-lang probe MC27).
#define NDMON_TERMINAL_INPUT_DATA 0300u
#define NDMON_TERMINAL_INPUT_STATUS 0302u
#define NDMON_TERMINAL_DATA_AVAILABLE (1u << 3)

// SINTRAN's input interrupt takes each byte off the card into the terminal's input buffer as it
// comes, which frees the UART for the next byte on the line; a read call then takes from that
// buffer. Shell mode does the same here: every look at the input first moves the byte the card
// holds into s_ndmon_in, so the line keeps moving at line speed while a call waits for a whole
// line (310B, 1B after an empty wait), and ndmonlib's look-ahead (peek_waiting) sees the bytes
// that have come and not the ones still on the line. The look is made on every try of a waiting
// call, which is made again on every machine step while it waits. 64 places: SINTRAN's terminal
// input ring buffer (DTxxR MAX, nd100x BUGS.md T1); when it is full, bytes wait on the line.
#define NDMON_INPUT_BUFFER 64u
static uint8_t s_ndmon_in[NDMON_INPUT_BUFFER];
static size_t s_ndmon_in_head = 0;
static size_t s_ndmon_in_count = 0;

static void ndmon_console_take_from_card(Device *dev)
{
    while (dev && s_ndmon_in_count < NDMON_INPUT_BUFFER &&
           (dev_read(dev, NDMON_TERMINAL_INPUT_STATUS) & NDMON_TERMINAL_DATA_AVAILABLE) != 0u)
    {
        /* As SINTRAN's terminal driver takes it: a capital letter when 52B has set them */
        s_ndmon_in[(s_ndmon_in_head + s_ndmon_in_count) % NDMON_INPUT_BUFFER] =
            nd100x_ndmon_received_byte((uint8_t)(dev_read(dev, NDMON_TERMINAL_INPUT_DATA) & 0xFFu));
        s_ndmon_in_count++;
    }
}

/* The card has a byte in its input data register: taken now, at the moment SINTRAN's input
 * interrupt would take it, so the capital letters of 52B apply to the bytes that land after the
 * call and not to one typed before it (lane 2, nd-lang probe GTOX). */
static void ndmon_console_byte_landed(Device *dev, void *context)
{
    (void)context;
    ndmon_console_take_from_card(dev);
}

static bool ndmon_console_char_available(void *ctx)
{
    ndmon_console_take_from_card((Device *)ctx);
    return s_ndmon_in_count > 0;
}

static int ndmon_console_read(void *ctx)
{
    if (!ndmon_console_char_available(ctx))
    {
        return -1;
    }
    const int b = s_ndmon_in[s_ndmon_in_head];
    s_ndmon_in_head = (s_ndmon_in_head + 1) % NDMON_INPUT_BUFFER;
    s_ndmon_in_count--;
    return b;
}

// The bytes that have come and are not read yet, oldest first, without taking them.
static size_t ndmon_console_peek(void *ctx, uint8_t *out, size_t max)
{
    ndmon_console_take_from_card((Device *)ctx);
    for (size_t i = 0; i < s_ndmon_in_count && i < max; i++)
    {
        out[i] = s_ndmon_in[(s_ndmon_in_head + i) % NDMON_INPUT_BUFFER];
    }
    return s_ndmon_in_count;
}

// The oldest key typed ahead that no program read, for the shell's command line: the bytes taken
// off the card, the card's own byte, then the keys still on the line. 7 bits; -1: none.
static int ndmon_shell_typed_ahead(void *ctx)
{
    int ch = ndmon_console_read(ctx);
    if (ch < 0)
    {
        ch = terminal_take_queued_key((Device *)ctx);
    }
    return ch < 0 ? -1 : (ch & 0177);
}

// No byte can come again: stdin has ended, every key read from it has gone through the card's
// input queue (the main loop puts keys there, and the card passes them on at line speed), and
// there is no telnet line to type on. Asked only when the card has no byte for the program.
static bool ndmon_console_input_ended(void *ctx)
{
#if !defined(__EMSCRIPTEN__) && !defined(__riscv)
    Device *dev = (Device *)ctx;
    return !config.telnetEnabled && kbd_input_ended() && dev &&
           terminal_input_room(dev) == TERMINAL_QUEUE_SIZE;
#else
    (void)ctx;
    return false;
#endif
}

// VScreen output handler - routes output to the right screen buffer
// and only prints to physical terminal if screen is active
static void v_screen_output_handler(Device *device, char c)
{
    if (!device)
    {
        return;
    }

    for (int i = 0; i < screen_count; i++)
    {
        if (screens[i].device == device)
        {
            if (i == 0)
            {
                // First console output ends the "Booting from ..." line.
                boot_status_done();
            }
            vscreen_write(&screens[i], c);
            if (i == active_screen && !menu_is_active(&menu_state))
            {
                charset_emit_host(c);
            }
            return;
        }
    }

    // Fallback: just print (if no menu visible)
    if (!menu_is_active(&menu_state))
    {
        charset_emit_host(c);
    }
}

// Dedicated printer output handler - routes to PrintJob, also feeds VScreen
static void printer_output_handler(Device *device, char c)
{
    if (!device)
    {
        return;
    }

    // Feed character to PrintJob manager
    if (print_job)
    {
        pj_put_char(print_job, c);
    }

    // Also write to VScreen if printer has one
    for (int i = 0; i < screen_count; i++)
    {
        if (screens[i].device == device)
        {
            vscreen_write(&screens[i], c);
            if (i == active_screen && !menu_is_active(&menu_state))
            {
                printf("%c", c);
            }
            return;
        }
    }
}

// Dedicated paper tape writer output handler - accumulates bytes
// Tape buffer is maintained in the device itself (PaperTapeWriterData.tapeBuffer).
// This handler stores to file on timeout or shutdown.
static time_t tape_writer_last_output_time = 0;
static bool tape_writer_active = false;
// The paper tape punch device, for host_tick (set in main).
static Device *s_ptw = NULL;

static void paper_tape_writer_output_handler(Device *device, char c)
{
    (void)c; // Data is stored in device's tapeBuffer already
    if (!device)
    {
        return;
    }
    tape_writer_last_output_time = time(NULL);
    tape_writer_active = true;
}

// Flush paper tape writer output to a .bpun file
static void flush_tape_writer(Device *ptw)
{
    if (!ptw || !tape_writer_active)
    {
        return;
    }

    size_t length = 0;
    const uint8_t *data = ptp_get_tape_data(ptw, &length);
    if (!data || length == 0)
    {
        return;
    }

    ensure_directory(get_tape_dir());
    tape_writer_job_number++;
    char filename[512];
    snprintf(filename, sizeof(filename), "%s/tape-%d.bpun", get_tape_dir(), tape_writer_job_number);

    FILE *f = fopen(filename, "wb");
    if (f)
    {
        fwrite(data, 1, length, f);
        fclose(f);
        LOG(LOG_CAT_TAPE, LOG_INFO, "Paper tape job %d saved: %s (%zu bytes)\n",
            tape_writer_job_number, filename, length);
    }
    tape_writer_active = false;
}

// Log output handler - routes Log() messages to the Log VScreen
static void log_screen_handler(LogCategory cat, LogLevel lvl, const char *msg, void *ctx)
{
    (void)cat;
    (void)lvl;
    (void)ctx;
    if (log_screen_index < 0)
    {
        return;
    }

    pthread_mutex_lock(&log_screen_mutex);
    for (const char *p = msg; *p; p++)
    {
        vscreen_write(&screens[log_screen_index], *p);
    }
    if (log_screen_index == active_screen && !menu_is_active(&menu_state))
    {
        fputs(msg, stdout);
        fflush(stdout);
    }
    pthread_mutex_unlock(&log_screen_mutex);
}

// Derive terminal display name using the same algorithm as the glass UI:
// Use logicalDevice if set, otherwise fall back to identCode.
static void make_terminal_name(char *buf, size_t bufsize, Device *dev)
{
    uint16_t num = dev->logicalDevice ? dev->logicalDevice : dev->identCode;
    snprintf(buf, bufsize, "Terminal %d", num);
}

// Find screen index for a device
static int find_screen_for_device(Device *device)
{
    for (int i = 0; i < screen_count; i++)
    {
        if (screens[i].device == device)
        {
            return i;
        }
    }
    return -1;
}

// Load paper tape from file
static void load_paper_tape_file(Device *ptr, const char *filename)
{
    if (!ptr || !filename)
    {
        return;
    }

    FILE *f = fopen(filename, "rb");
    if (!f)
    {
        fprintf(stderr, "Failed to open paper tape file: %s\n", filename);
        return;
    }

    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);

    if (size <= 0)
    {
        fclose(f);
        fprintf(stderr, "Paper tape file is empty: %s\n", filename);
        return;
    }

    uint8_t *data = malloc((size_t)size);
    if (!data)
    {
        fclose(f);
        fprintf(stderr, "Failed to allocate memory for paper tape\n");
        return;
    }

    if (fread(data, 1, (size_t)size, f) != (size_t)size)
    {
        free(data);
        fclose(f);
        fprintf(stderr, "Failed to read paper tape file\n");
        return;
    }
    fclose(f);

    ptr_load_tape(ptr, data, (size_t)size);
    free(data);
}


// Copy the machine flags given on the command line into a machine config, so
// --show-config and --write-config describe the machine this command line
// would run (CLI wins over the INI). Only flags that were actually given are
// copied; an unset flag leaves the INI / built-in value alone.
// Returns false (with a message on stderr) for a --boot type the INI cannot
// express.
static bool apply_cli_to_machine_config(MachineConfig *mc, const Config *cfg)
{
    if (cfg->cpuType)
    {
        CpuType t;
        if (!cpumodel_from_name(cfg->cpuType, &t))
        {
            fprintf(stderr, "Invalid --cputype '%s'.\n", cfg->cpuType);
            return false;
        }
        mc->cpu_model = (int)t;
    }
    if (cfg->fppSet)
    {
        mc->fpp_bits = cfg->fppBits;
    }
    if (cfg->rtcSet)
    {
        mc->rtc_wall = cfg->rtcWall;
    }
    if (cfg->mmsSet)
    {
        mc->mms = cfg->mmsType;
    }
    if (cfg->memorySet)
    {
        mc->runtime.memory_mb = cfg->memoryMB;
    }

    // Disk images.
    for (int i = 0; i < 4; i++)
    {
        if (cfg->smdFile[i] && !mc_set_disk(mc, CTRL_SMD, 0, i, SCSI_UNIT_HDD, cfg->smdFile[i]))
        {
            fprintf(stderr, "nd100x: cannot add --smd%d to the machine config\n", i);
            return false;
        }
    }
    for (int i = 0; i < 2; i++)
    {
        if (cfg->wdFile[i] &&
            !mc_set_disk(mc, CTRL_WINCHESTER, 0, i, SCSI_UNIT_HDD, cfg->wdFile[i]))
        {
            fprintf(stderr, "nd100x: cannot add --wd%d to the machine config\n", i);
            return false;
        }
    }
    for (int i = 0; i < SCSI_MAX_UNITS; i++)
    {
        SCSIUnitType media = (cfg->scsiType[i] == SCSI_UNIT_NONE) ? SCSI_UNIT_HDD : cfg->scsiType[i];
        if (cfg->scsiFile[i] && !mc_set_disk(mc, CTRL_SCSI, 0, i, media, cfg->scsiFile[i]))
        {
            fprintf(stderr, "nd100x: cannot add --scsi%d to the machine config\n", i);
            return false;
        }
    }
    if (cfg->cdcFile)
    {
        snprintf(mc->runtime.cdc, sizeof(mc->runtime.cdc), "%s", cfg->cdcFile);
    }
    if (cfg->drumFile)
    {
        snprintf(mc->runtime.drum, sizeof(mc->runtime.drum), "%s", cfg->drumFile);
    }

    // HDLC links.
    for (int i = 0; i < cfg->hdlcCount; i++)
    {
        McController *h = mc_find_or_add_controller(mc, CTRL_HDLC, cfg->hdlc[i].deviceNum);
        if (!h)
        {
            fprintf(stderr, "nd100x: cannot add --hdlc=%d to the machine config\n",
                    cfg->hdlc[i].deviceNum);
            return false;
        }
        h->enabled = true;
        h->hdlc_is_server = cfg->hdlc[i].isServer;
        h->hdlc_is_serial = cfg->hdlc[i].isSerial;
        if (cfg->hdlc[i].isSerial)
        {
            snprintf(h->hdlc_device, sizeof(h->hdlc_device), "%s", cfg->hdlc[i].address);
            h->hdlc_baud = cfg->hdlc[i].baud;
        }
        else
        {
            snprintf(h->hdlc_host, sizeof(h->hdlc_host), "%s",
                     cfg->hdlc[i].address ? cfg->hdlc[i].address : "");
            h->hdlc_port = cfg->hdlc[i].port;
        }
    }

    // Ethernet II card (thumbwheel 0). Each CLI option overrides only its own key.
    if (cfg->ethEnabled)
    {
        McController *e = mc_find_or_add_controller(mc, CTRL_ETHERNET, 0);
        if (!e)
        {
            fprintf(stderr, "nd100x: cannot add --eth0 to the machine config\n");
            return false;
        }
        e->enabled = true;
        snprintf(e->eth_net, sizeof(e->eth_net), "%s", cfg->ethSpec ? cfg->ethSpec : "");
        if (cfg->ethBank != 0)
        {
            e->eth_bank = cfg->ethBank;
        }
        if (cfg->ethTraceFile)
        {
            snprintf(e->eth_trace, sizeof(e->eth_trace), "%s", cfg->ethTraceFile);
        }
    }

    // Boot device.
    switch (cfg->bootType)
    {
    case BOOT_NONE:
        break;
    case BOOT_FLOPPY:
    case BOOT_SMD:
    case BOOT_SCSI:
    case BOOT_WINCHESTER:
        mc->boot.is_disc = true;
        mc->boot.type = (cfg->bootType == BOOT_FLOPPY)   ? CTRL_FLOPPY
                        : (cfg->bootType == BOOT_SMD)    ? CTRL_SMD
                        : (cfg->bootType == BOOT_SCSI)   ? CTRL_SCSI
                                                         : CTRL_WINCHESTER;
        mc->boot.wheel = 0;
        mc->boot.unit = cfg->bootUnit;
        break;
    case BOOT_CDC:
        mc->boot.is_disc = false;
        mc->boot.file_boot_type = BOOT_CDC;
        mc->boot.file[0] = '\0';
        break;
    case BOOT_BPUN:
    case BOOT_AOUT:
        mc->boot.is_disc = false;
        mc->boot.file_boot_type = cfg->bootType;
        snprintf(mc->boot.file, sizeof(mc->boot.file), "%s", cfg->imageFile ? cfg->imageFile : "");
        break;
    default:
        fprintf(stderr,
                "nd100x: this --boot type cannot be written to a machine config; the INI "
                "[boot] device takes <type>.<wheel>.<unit>, bpun:FILE, aout:FILE, cdc or none\n");
        return false;
    }

    // Runtime options.
    if (cfg->telnetEnabled)
    {
        mc->runtime.telnet_port = cfg->telnetPort;
    }
    if (cfg->telnetConsole)
    {
        mc->runtime.telnet_console = true;
    }
    if (cpu_throttle_get_enabled())
    {
        mc->runtime.throttle_mhz = cpu_throttle_get_mhz();
    }
    if (cfg->charset != CHARSET_OFF)
    {
        snprintf(mc->runtime.charset, sizeof(mc->runtime.charset), "%s", charset_name(cfg->charset));
        for (char *p = mc->runtime.charset; *p; p++)
        {
            *p = (char)tolower((unsigned char)*p);
        }
    }
    if (cfg->consoleLf >= 0)
    {
        mc->runtime.console_lf = cfg->consoleLf;
    }
    if (cfg->printDir)
    {
        snprintf(mc->runtime.printdir, sizeof(mc->runtime.printdir), "%s", cfg->printDir);
    }
    if (cfg->tapeDir)
    {
        snprintf(mc->runtime.tapedir, sizeof(mc->runtime.tapedir), "%s", cfg->tapeDir);
    }
    if (cfg->debuggerEnabled)
    {
        mc->runtime.debugger_port = cfg->debuggerPort;
    }
    if (cfg->traceEnabled)
    {
        mc->runtime.trace = true;
    }
    if (cfg->verbose)
    {
        mc->runtime.verbose = true;
    }
    if (!cfg->bootStatus)
    {
        mc->runtime.boot_status = false;
    }
    if (cfg->logSpec)
    {
        snprintf(mc->runtime.log_spec, sizeof(mc->runtime.log_spec), "%s", cfg->logSpec);
    }
    if (cfg->shellEnabled)
    {
        mc->runtime.shell_enabled = true;
    }
    if (cfg->nd100Root)
    {
        snprintf(mc->runtime.nd100_root, sizeof(mc->runtime.nd100_root), "%s", cfg->nd100Root);
    }
    if (cfg->scriptPath)
    {
        snprintf(mc->runtime.script, sizeof(mc->runtime.script), "%s", cfg->scriptPath);
    }
    return true;
}

// The machine one run describes: the INI at ini_path (or the built-in defaults when
// it is NULL), then the machine flags of this command line on top (CLI wins), then
// validated. --show-config, --write-config and a --config boot all come through
// here, so what --show-config prints is the machine that boots.
// Returns false after printing the reason on stderr.
static bool resolve_machine_config(MachineConfig *mc, const char *ini_path, const Config *cfg)
{
    char mc_err[MC_ERR_LEN];
    if (ini_path)
    {
        /* An INI fully specifies the controllers, so start from the
         * controller-less baseline before loading. */
        mc_init_baseline(mc);
        if (!mc_load_file(mc, ini_path, mc_err, sizeof(mc_err)))
        {
            fprintf(stderr, "Config error: %s\n", mc_err);
            return false;
        }
    }
    else
    {
        mc_set_defaults(mc);
    }

    // The machine flags on this command line win over the INI.
    if (!apply_cli_to_machine_config(mc, cfg))
    {
        return false;
    }

    if (!mc_validate(mc, mc_err, sizeof(mc_err)))
    {
        fprintf(stderr, "Config error: %s\n", mc_err);
        return false;
    }
    return true;
}

// The host's work between two slices of the machine loop: the boot line, the print job and
// paper tape time-outs, the keyboard, the F12 menu and the screen switch. The machine loop below
// calls it after every slice, and so does the run library for a program the shell started
// (nd100_run_execute, src/ndmon/nd100_run.c), so both run the same steps in the same order.
static void host_tick(void *host)
{
    (void)host;
    CPURunMode run_mode = cpu_get_run_mode();
    boot_status_tick(run_mode == CPU_PAUSED || run_mode == CPU_BREAKPOINT);

    // Check for print job timeout
    if (print_job)
    {
        pj_check_timeout(print_job);
    }

    // Check for paper tape writer timeout (flush to file)
    if (tape_writer_active && s_ptw)
    {
        time_t now = time(NULL);
        if (tape_writer_last_output_time > 0 &&
            (now - tape_writer_last_output_time) >= TAPE_WRITER_JOB_TIMEOUT)
        {
            flush_tape_writer(s_ptw);
        }
    }

    // Handle keyboard input. While the active terminal's input queue is full,
    // no key is taken from the keyboard or the --pipe stream: the rest of a long
    // paste waits there, as on a real terminal that sends no faster than the line
    // carries it (terminal_tick paces the line; BUGS.md T1). One key event can
    // hold up to 32 bytes, so that much room is wanted.
    bool input_full = (run_mode != CPU_PAUSED) && (run_mode != CPU_BREAKPOINT) &&
                      !menu_is_active(&menu_state) && screens[active_screen].device &&
                      screens[active_screen].isInputCapable &&
                      screens[active_screen].localActive &&
                      terminal_input_room(screens[active_screen].device) < 32;
    if (run_mode != CPU_SHUTDOWN && !input_full)
    {
        KeyEvent key = kbd_read_key_event();

        // The F12 menu and Alt+N redraw the whole screen; drop the boot line first.
        if (key.type == KEY_F12 || key.type == KEY_ALT_DIGIT)
        {
            boot_status_done();
        }

        // If menu is active, route keys to menu and check timeouts
        if (menu_is_active(&menu_state))
        {
#if !defined(__EMSCRIPTEN__)
            menu_tick(&menu_state, telnet_server);
            if (key.type != KEY_NONE)
            {
                menu_process_key(&menu_state, &key, telnet_server);
            }
#else
            menu_tick(&menuState, NULL);
            if (key.type != KEY_NONE)
            {
                menu_process_key(&menuState, &key, NULL);
            }
#endif
        }
        else if (key.type == KEY_ALT_DIGIT)
        {
            int alt_screen = key.ch - '0';
            if (alt_screen > 0 && alt_screen <= screen_count)
            {
                int target = alt_screen - 1;
#if !defined(__EMSCRIPTEN__)
                // Block switching to telnet-connected terminal
                if (telnet_server &&
                    telnet_is_device_connected(telnet_server, screens[target].device))
                {
                    // Terminal in use by telnet - ignore
                }
                else
#endif
                {
                    // If not locally active, re-activate it
#if !defined(__EMSCRIPTEN__)
                    if (telnet_server && screens[target].isInputCapable &&
                        !screens[target].localActive)
                    {
                        screens[target].localActive = true;
                        telnet_set_device_locally_active(telnet_server, screens[target].device,
                                                         true);
                        set_terminal_carrier(screens[target].device, false);
                    }
#endif
                    active_screen = target;
                    vscreen_redraw(&screens[active_screen]);
                }
            }
        }
        else if (key.type == KEY_F12)
        {
            // F12 - enter non-blocking menu
#if !defined(__EMSCRIPTEN__)
            menu_enter(&menu_state, telnet_server);
#else
            menu_enter(&menuState, NULL);
#endif
        }
        else if (key.type != KEY_NONE)
        {
            // Process regular characters - forward every raw byte in the
            // event (covers KEY_CHAR, KEY_ESCAPE, KEY_UNKNOWN multi-byte
            // escape sequences the emulated terminal may want to consume).
            // When a national charset is active, collapse UTF-8/Latin-1
            // accented keystrokes (e.g. 'ae') to their single 7-bit code
            // ('{') before queueing. CHARSET_OFF copies verbatim.
            char mapped_seq[32];
            int mapped_len =
                charset_translate_input(key.seq, key.seqLen, mapped_seq, sizeof(mapped_seq));
            for (int i = 0; i < mapped_len; i++)
            {
                char ch = mapped_seq[i];
                terminal_input_trace('K', NULL, (uint8_t)ch);

#if !defined(__EMSCRIPTEN__) && !defined(__riscv)
                // --pipe control framing (0xFF <cmd> \n) is intercepted here as a command
                // (e.g. floppy hot-swap), NOT forwarded to the emulated terminal as keystrokes.
                if (config.pipeMode && pipe_control_feed(ch))
                {
                    continue;
                }
#endif

                // ND doesnt like \n: a LF typed becomes CR, unless --console-lf=lf
                // ([runtime] console_lf = lf) asks for the LF (012) itself.
                if (ch == '\n' && config.consoleLf != 1)
                {
                    ch = '\r';
                }

                if ((run_mode == CPU_PAUSED) || (run_mode == CPU_BREAKPOINT))
                {
                    terminal_input_trace('D', NULL, (uint8_t)ch);
                    debugger_kbd_input(ch);
                }
                else
                {
                    // Route keyboard input to the active screen's device (if input capable and locally active)
                    if (screens[active_screen].isInputCapable &&
                        screens[active_screen].localActive && screens[active_screen].device)
                    {
                        terminal_queue_key_code(screens[active_screen].device, ch);
                    }
                    else
                    {
                        terminal_input_trace('X', NULL, (uint8_t)ch);
                    }
                }
            }
        }
    }
}

/* --dump: a machine of its own, filled from the dump, and the DAP server on it until the process is
 * stopped. The exit code. */
#if defined(WITH_DEBUGGER) && defined(ND100X_WITH_NDMON)
static volatile sig_atomic_t s_dump_end;

static void end_dump(int sig)
{
    (void)sig;
    s_dump_end = 1;
}

static int serve_dump(const char *path, int port)
{
    static Nd100LoadedDump dump;
    char why[400] = "";
    Nd100MachineSettings ms;
    nd100_run_machine_defaults(&ms);
    ms.memory_mb = 16; /* every page a dump can have */
    if (nd100_run_machine_start(&ms, why, sizeof why) != 0 || nd100_dump_load(path, &dump, why, sizeof why) != 0)
    {
        fprintf(stderr, "nd100x: %s: %s\n", path, why);
        return EXIT_FAILURE;
    }
    const size_t n = strlen(dump.text);
    printf("Dump of %s: %s%s", dump.program, dump.text + strspn(dump.text, "\r\n"),
           n != 0 && dump.text[n - 1u] == '\n' ? "" : "\n");
    if (dump.cut)
    {
        printf("Not all of its memory is in the dump (its size limit)\n");
    }
    (void)signal(SIGINT, end_dump);
    (void)signal(SIGTERM, end_dump);
#ifdef SIGHUP
    (void)signal(SIGHUP, end_dump); /* a closed terminal */
#endif
    int r = EXIT_SUCCESS;
    if (debugger_add_dump(dump.cpu, 1, dump.program, dump.text) != 0 || debugger_serve(port) != 0)
    {
        fprintf(stderr, "nd100x: the DAP server cannot be started on port %d\n", port);
        r = EXIT_FAILURE;
    }
    else
    {
        printf("DAP server listening on port %d\n", port);
        fflush(stdout);
        while (!s_dump_end)
        {
            sleep_ms(100);
        }
        debugger_stop_thread();
    }
    debugger_remove_program(dump.cpu, 0);
    nd100_dump_unload(&dump);
    nd100_run_machine_stop();
    return r;
}
#else
static int serve_dump(const char *path, int port)
{
    (void)port;
    fprintf(stderr, "nd100x: %s: a dump is opened by a build with the debugger and ndmonlib only\n", path);
    return EXIT_FAILURE;
}
#endif

#if !defined(__EMSCRIPTEN__)
// Offer one terminal to telnet clients. The console has no carrier callback: a dropped telnet line
// must not reach SINTRAN as a lost line, just as nobody can hang up the real console.
static void telnet_offer_terminal(Device *dev, bool is_console)
{
    // Use VScreen name (derived from logicalDevice) for telnet display
    int si = find_screen_for_device(dev);
    TelnetTerminalInfo info = {
        .device = dev,
        .identCode = dev->identCode,
        .ioAddress = dev->startAddress,
        .name = (si >= 0) ? screens[si].name : dev->memoryName,
        .inputFunc = terminal_queue_key_code,
        .origOutput = dev->charCallbacks.outputFunc,
        .carrierFunc = is_console ? NULL : set_terminal_carrier,
        .inputRoomFunc = terminal_input_room,
        .isConsole = is_console,
    };
    if (telnet_register_terminal(telnet_server, &info))
    {
        // Replace output handler with telnet-aware version
        dev_set_character_output(dev, telnet_output_handler);
    }
}

// Create the telnet server, offer the terminals (terminals[0] is terminal 5; NULL = not in this
// machine) and start it. Terminals 8 and up start free for telnet, 5-7 and the console stay on the
// local screens - with --telnet-console every one of them is free. False: it could not start.
static bool telnet_server_setup(Device *console, Device *const *terminals, int terminal_count)
{
    TelnetServerConfig tc = {
        .port = config.telnetPort, .maxConnections = 8, .transport = TRANSPORT_TELNET};
    telnet_server = telnet_create(&tc);
    if (!telnet_server)
    {
        return false;
    }

    if (config.telnetConsole)
    {
        telnet_offer_terminal(console, true);
        screens[0].localActive = false; // screen 0 is the console
    }
    for (int i = 0; i < terminal_count; i++)
    {
        if (!terminals[i])
        {
            continue;
        }
        telnet_offer_terminal(terminals[i], false);
        int si = find_screen_for_device(terminals[i]);
        if (si >= 0 && (config.telnetConsole || i >= 3))
        {
            screens[si].localActive = false;
        }
    }

    // Sync locallyActive flags to telnet server (match by device pointer)
    for (int si = 0; si < screen_count; si++)
    {
        if (screens[si].device)
        {
            telnet_set_device_locally_active(telnet_server, screens[si].device,
                                             screens[si].localActive);
        }
    }
    return telnet_start(telnet_server);
}
#endif

int main(int argc, char *argv[])
{

    // Initialize the configuration
    config_init(&config);

    // Parse command line arguments
    if (!config_parse_command_line(&config, argc, argv))
    {
        config_print_help(argv[0]);
        return EXIT_FAILURE;
    }

    // Quiet start-up: without --verbose only warnings and errors are logged.
    // The .ini [runtime] verbose and log keys and --log are applied later and
    // still win.
    if (!config.verbose)
    {
        (void)log_parse_spec("*:warn");
    }

    // Show help if requested
    if (config.showHelp)
    {
        config_print_help(argv[0]);
        return EXIT_SUCCESS;
    }

    if (config.dumpFile)
    {
        return serve_dump(config.dumpFile, config.debuggerPort);
    }

    // Resolve and (optionally) print the machine configuration.
    // --config/--ini names the INI; otherwise autoload <binaryname>.ini if it
    // exists. With --show-config we validate + print the resolved machine and
    // exit without booting.
    if (config.showConfig || config.writeConfig)
    {
        MachineConfig mc;
        char mc_err[MC_ERR_LEN];

        char ini_name[MC_PATH_LEN];
        const char *ini_path = config.iniFile;
        if (!ini_path)
        {
            mc_default_ini_name(argv[0], ini_name, sizeof(ini_name));
            FILE *probe = fopen(ini_name, "r");
            if (probe)
            {
                fclose(probe);
                ini_path = ini_name;
            }
        }

        if (!ini_path && config.showConfig)
        {
            printf("(no INI file found; showing built-in defaults)\n");
        }
        if (!resolve_machine_config(&mc, ini_path, &config))
        {
            return EXIT_FAILURE;
        }

        if (config.writeConfig)
        {
            if (!mc_write_file(&mc, config.writeConfig, mc_err, sizeof(mc_err)))
            {
                fprintf(stderr, "Config error: %s\n", mc_err);
                return EXIT_FAILURE;
            }
            printf("Wrote machine config to %s\n", config.writeConfig);
        }
        if (config.showConfig)
        {
            mc_print(&mc, stdout);
        }
        return EXIT_SUCCESS;
    }

    // Resolve an explicit --config INI into the machine model. This drives the
    // machine build (see apply_machine_config) and the boot device. Autoloaded
    // INI does not yet drive a normal boot - only an explicit --config does, so
    // existing invocations without --config are unaffected.
    if (config.iniFile)
    {
        // The same resolution as --show-config, so what it prints is what boots:
        // the INI, then the machine flags on this command line on top of it.
        // This path used to load the INI alone, and a --scsiN, --smdN or
        // --cputype given next to --config was dropped without a word
        // (BUGS.md L1, measured 2026-11-08 with --scsi1=tape:).
        if (!resolve_machine_config(&machine_config, config.iniFile, &config))
        {
            return EXIT_FAILURE;
        }
        use_machine_config = true;

        // Translate the INI boot device into the loader's boot type/unit.
        if (machine_config.boot.is_disc)
        {
            config.bootType = boot_type_for_ctrl(machine_config.boot.type);
            config.bootUnit = machine_config.boot.unit;

            /*
             * ...and its IMAGE, which the loader still needs as a filename.
             *
             * [boot] device = floppy.0.0 names controller floppy.0 unit 0, and
             * that unit's image is in [controller.floppy.0] disk0 - but they are
             * two different things to the loader: the disk0 key drives the
             * CONTROLLER's mount table (via mc_apply_devices), while
             * machine_program_load() takes the boot image as a separate
             * image_file argument. Without this, a floppy boot from an INI
             * reached bpun_load() with a NULL filename and failed with
             * "Failed to open BPUN file '(null)'" - the .ini looked right and the
             * boot device was right, and the filename simply never arrived.
             *
             * Harmless for the other disc types: BOOT_SMD, BOOT_SCSI and
             * BOOT_WINCHESTER each mount only when machine_is_mounted() says the
             * unit is not mounted yet, and mc_apply_devices() has already mounted
             * it, so they ignore image_file and boot through devmgr_boot_from().
             * BOOT_FLOPPY is the one that consumes it.
             *
             * A CLI --image still wins: only an unset imageFile is filled in.
             */
            if (!config.imageFile)
            {
                for (int bi = 0; bi < machine_config.controllerCount; bi++)
                {
                    const McController *bc = &machine_config.controllers[bi];
                    if (bc->type != machine_config.boot.type ||
                        bc->wheel != machine_config.boot.wheel)
                    {
                        continue;
                    }
                    int bu = machine_config.boot.unit;
                    if (bu >= 0 && bu < MC_MAX_DISK_SLOTS && bc->disks[bu].present &&
                        bc->disks[bu].image[0])
                    {
                        config.imageFile = strdup(bc->disks[bu].image);
                        if (!config.imageFile)
                        {
                            fprintf(stderr, "nd100x: out of memory\n");
                            exit(1);
                        }
                    }
                    break;
                }
            }
        }
        else
        {
            config.bootType = machine_config.boot.file_boot_type;
            if (!config.imageFile && machine_config.boot.file[0])
            {
                config.imageFile = strdup(machine_config.boot.file);
                if (!config.imageFile)
                {
                    fprintf(stderr, "nd100x: out of memory\n");
                    exit(1);
                }
            }
        }

        // Apply [runtime] settings as defaults. A CLI flag always wins, so only
        // apply an INI value when the corresponding CLI option was not given
        // (detected via its default-initialized value in config).
        const MC_Runtime *rt = &machine_config.runtime;
        if (!config.telnetEnabled && rt->telnet_port > 0)
        {
            config.telnetEnabled = true;
            config.telnetPort = rt->telnet_port;
        }
        if (rt->telnet_console)
        {
            config.telnetConsole = true;
            config.telnetEnabled = true; // on the default port when no telnet = PORT was given
        }
        if (!config.debuggerEnabled && rt->debugger_port > 0)
        {
            config.debuggerEnabled = true;
            config.debuggerPort = rt->debugger_port;
        }
        if (!config.traceEnabled && rt->trace)
        {
            config.traceEnabled = true;
        }
        if (!config.verbose && rt->verbose)
        {
            config.verbose = true;
            (void)log_parse_spec("*:info");
        }
        if (!rt->boot_status)
        {
            config.bootStatus = false;
        }
        if (rt->log_spec[0] && log_parse_spec(rt->log_spec) != 0)
        {
            fprintf(stderr, "nd100x: invalid [runtime] log = %s in the .ini\n", rt->log_spec);
            exit(1);
        }
        if (!config.monLogFile && rt->mon_log[0])
        {
            config.monLogFile = strdup(rt->mon_log);
            if (!config.monLogFile)
            {
                fprintf(stderr, "nd100x: out of memory\n");
                exit(1);
            }
        }
        if (!config.traceFloat && rt->trace_float[0])
        {
            config.traceFloat = true;
            if (strcmp(rt->trace_float, "on") != 0)
            {
                config.traceFloatFile = strdup(rt->trace_float);
                if (!config.traceFloatFile)
                {
                    fprintf(stderr, "nd100x: out of memory\n");
                    exit(1);
                }
            }
        }
        if (!config.traceNd110 && rt->trace_nd110[0])
        {
            config.traceNd110 = true;
            if (strcmp(rt->trace_nd110, "on") != 0)
            {
                config.traceNd110File = strdup(rt->trace_nd110);
                if (!config.traceNd110File)
                {
                    fprintf(stderr, "nd100x: out of memory\n");
                    exit(1);
                }
            }
        }
        if (config.ringAtPf < 0 && rt->ring_at_pf > 0)
        {
            config.ringAtPf = rt->ring_at_pf;
        }
        if (config.ringAtClpt < 0 && rt->ring_at_clpt > 0)
        {
            config.ringAtClpt = rt->ring_at_clpt;
        }
        /* The recorder (cpu_recorder.h): the command line wins. */
        if (!config.recordCode && rt->record_code[0])
        {
            config.recordCode = strdup(rt->record_code);
            if (!config.recordCode)
            {
                fprintf(stderr, "nd100x: out of memory\n");
                exit(1);
            }
        }
        if (!config.recordWrites && rt->record_writes[0])
        {
            config.recordWrites = strdup(rt->record_writes);
            if (!config.recordWrites)
            {
                fprintf(stderr, "nd100x: out of memory\n");
                exit(1);
            }
        }
        if (config.charset == CHARSET_OFF && rt->charset[0] && strcmp(rt->charset, "off") != 0)
        {
            CharsetVariant cs;
            if (charset_from_name(rt->charset, &cs))
            {
                config.charset = cs;
            }
        }
        if (config.consoleLf < 0 && rt->console_lf >= 0)
        {
            config.consoleLf = rt->console_lf; /* --console-lf wins */
        }
        if (!config.printDir && rt->printdir[0])
        {
            config.printDir = strdup(rt->printdir);
            if (!config.printDir)
            {
                fprintf(stderr, "nd100x: out of memory\n");
                exit(1);
            }
        }
        if (!config.tapeDir && rt->tapedir[0])
        {
            config.tapeDir = strdup(rt->tapedir);
            if (!config.tapeDir)
            {
                fprintf(stderr, "nd100x: out of memory\n");
                exit(1);
            }
        }
        if (rt->throttle_mhz > 0)
        {
            cpu_throttle_set_enabled(true);
            cpu_throttle_set_mhz(rt->throttle_mhz);
        }
        if (rt->host_cpu_full >= 0)
        {
            cpu_idle_set_host_cpu_full(rt->host_cpu_full != 0, false);   /* --host-cpu wins */
        }
        if (rt->idle_count >= 0)
        {
            cpu_idle_set_count((uint32_t)rt->idle_count, false);   /* --idle-count wins */
        }
        // NORD TSS optional devices: install from the .ini drum=/cdc= keys unless the
        // matching --drum/--cdc flag already supplied a path (CLI wins). Both feed the
        // SAME config.drumFile/cdcFile the CLI sets, so the "install only when non-NULL"
        // gate in initialize() turns them on. Default (neither) leaves both OFF.
        if (!config.drumFile && rt->drum[0])
        {
            config.drumFile = strdup(rt->drum);
            if (!config.drumFile)
            {
                fprintf(stderr, "nd100x: out of memory\n");
                exit(1);
            }
        }
        if (!config.cdcFile && rt->cdc[0])
        {
            config.cdcFile = strdup(rt->cdc);
            if (!config.cdcFile)
            {
                fprintf(stderr, "nd100x: out of memory\n");
                exit(1);
            }
        }
        // Installed memory: the .ini memory= key applies only when --memory was NOT given
        // on the CLI (memorySet), so the CLI value wins.
        if (!config.memorySet && rt->memory_mb)
        {
            config.memoryMB = rt->memory_mb;
        }
        // Interactive shell: CLI --monitor/--shell wins; INI shell= applies if CLI didn't set it
        if (!config.shellEnabled && rt->shell_enabled)
        {
            config.shellEnabled = true;
        }
        if (!config.nd100Root && rt->nd100_root[0])
        {
            config.nd100Root = strdup(rt->nd100_root);
            if (!config.nd100Root)
            {
                fprintf(stderr, "nd100x: out of memory\n");
                exit(1);
            }
        }
        if (!config.scriptPath && rt->script[0])
        {
            config.scriptPath = strdup(rt->script);
            if (!config.scriptPath)
            {
                fprintf(stderr, "nd100x: out of memory\n");
                exit(1);
            }
        }
    }

    if (config.debuggerEnabled && config.verbose)
    {
        printf("DAP Debugger enabled on port %d\n", config.debuggerPort);
    }

    // Set global variables from config
    g_disasm = config.disasmEnabled;
    g_start_addr = config.startAddress;
    // --log after the .ini [runtime] log key, so the CLI wins per category.
    // The spec was already checked when the command line was parsed.
    // --smd-debug / --scsi-debug are aliases for --log=smd:debug / scsi:debug;
    // applied first, so an explicit --log still decides.
    if (config.smdDebug)
    {
        log_set_level(LOG_CAT_SMD, LOG_DEBUG);
    }
    if (config.scsiDebug)
    {
        log_set_level(LOG_CAT_SCSI, LOG_DEBUG);
    }
    if (config.logSpec)
    {
        (void)log_parse_spec(config.logSpec);
    }
    // The vendored NCR 5386 port reads its own switch.
    scsi_debug_enabled = Log_IsEnabled(LOG_CAT_SCSI, LOG_DEBUG) ? 1 : 0;

    // CPU diagnostic traces (were the ND100X_TRACE_* environment variables).
    if (config.traceNd110 && cpu_trace_nd110_set(config.traceNd110File) != 0)
    {
        fprintf(stderr, "nd100x: cannot open the --trace-nd110 file %s\n", config.traceNd110File);
        exit(1);
    }
    if (config.traceFloat && cpu_trace_float_set(config.traceFloatFile) != 0)
    {
        fprintf(stderr, "nd100x: cannot open the --trace-float file %s\n", config.traceFloatFile);
        exit(1);
    }
    if (config.ringAtPf > 0)
    {
        mms_cpu_set_ring_at_pf(config.ringAtPf);
    }
    if (config.ringAtClpt > 0)
    {
        cpu_set_ring_at_clpt(config.ringAtClpt);
    }
    if (config.recordCode || config.recordWrites)
    {
        char why[512];
        if (config.recordCode && recorder_code_start(config.recordCode, why, sizeof why) != 0)
        {
            fprintf(stderr, "nd100x: %s\n", why);
            exit(1);
        }
        if (config.recordWrites &&
            recorder_writes_start_spec(config.recordWrites, why, sizeof why) != 0)
        {
            fprintf(stderr, "nd100x: %s\n", why);
            exit(1);
        }
    }

    g_cpu_trace = config.traceEnabled;
    g_bsd_debug = config.bsdDebug;
    g_cpu_max_instr = config.maxInstructions;
    g_cpu_breakpoint_enabled = config.breakpointEnabled;
    g_cpu_breakpoint_addr = (uint16_t)config.breakpointAddr;
    g_cpu_ring_dump_size = config.ringDumpSize;
    charset_set(config.charset); // local-console national 7-bit charset (telnet/TCP unaffected)

    initialize();

    // Arm command-line memory watchpoints (--watch). These use the same fast
    // in-CPU watchpoint engine as DAP, but run at full native speed: on a hit
    // with no debugger attached, the CPU halts (message + ring dump).
#ifdef WITH_DEBUGGER
    for (int i = 0; i < config.watchCount; i++)
    {
        WatchpointType wt = (WatchpointType)config.watch[i].type;
        const char *type_str = (wt == WATCH_READ) ? "r" : (wt == WATCH_WRITE) ? "w" : "rw";
        int rc;
        if (config.watch[i].isPhysical)
        {
            rc = bkpt_phys_watchpoint_add(config.watch[i].address, wt, -1);
        }
        else
        {
            rc = bkpt_watchpoint_add((uint16_t)(config.watch[i].address & 0xFFFF), wt,
                                     WATCH_SPACE_ANY, -1);
        }
        if (rc != 0)
        {
            fprintf(stderr, "Failed to arm watchpoint at %06o\n", config.watch[i].address);
        }
        else
        {
            fprintf(stderr, "Watchpoint armed: %s %06o (%s)\n",
                    config.watch[i].isPhysical ? "phys" : "virt", config.watch[i].address,
                    type_str);
        }
    }
    /* --watch-skip N: ignore the first N watchpoint hits before halting.
     * (declared here; cpu_protos.h is auto-generated so cannot host the extern) */
    g_watchpoint_skip_hits = config.watchSkip;
    g_watchpoint_min_value = config.watchMinValue;
    if (config.watchSkip > 0)
    {
        fprintf(stderr, "Watchpoint skip: ignoring first %d hit(s)\n", config.watchSkip);
    }
    if (config.watchMinValue > 0)
    {
        fprintf(stderr, "Watchpoint min-value: %06o\n", config.watchMinValue);
    }
#else
    if (config.watchCount > 0)
    {
        fprintf(stderr, "Warning: --watch requires a debugger-enabled build; ignoring\n");
    }
#endif

    // Add HDLC devices if configured via command line. With --config they are in
    // machine_config already (apply_cli_to_machine_config) and mc_apply_devices()
    // added them; adding them here as well would give each line twice.
    for (int i = 0; !use_machine_config && i < config.hdlcCount; i++)
    {
        if (config.hdlc[i].isSerial)
        {
            machine_add_hdlc_serial(config.hdlc[i].deviceNum, config.hdlc[i].address,
                                    config.hdlc[i].baud);
            continue;
        }
        machine_add_hdlc(config.hdlc[i].deviceNum, config.hdlc[i].isServer, config.hdlc[i].address,
                         config.hdlc[i].port);
    }

    // =========================================================
    // Set up terminal devices with VScreen output handlers
    // =========================================================
    Device *terminal = devmgr_get_device_by_address(0300);
    if (!terminal)
    {
        printf("Terminal device not found\n");
        return EXIT_FAILURE;
    }

    // Initialize VScreens for all character devices
    screen_count = 0;

    // Screen 0: Console terminal
    vscreen_init(&screens[screen_count], "Console", terminal, 80, true);
    dev_set_character_output(terminal, v_screen_output_handler);
    screen_count++;

    // Additional terminals - names derived from logicalDevice (same algorithm as glass UI)
    static const uint16_t term_addresses[] = {0340, 0350, 0360, 0370, 01300, 01310, 01320};
    Device *extra_terminals[7] = {0};
    char tname[32];

    for (int i = 0; i < 7; i++)
    {
        extra_terminals[i] = devmgr_get_device_by_address(term_addresses[i]);
        if (extra_terminals[i])
        {
            make_terminal_name(tname, sizeof(tname), extra_terminals[i]);
            vscreen_init(&screens[screen_count], tname, extra_terminals[i], 80, true);
            dev_set_character_output(extra_terminals[i], v_screen_output_handler);
            screen_count++;
        }
    }

    // Create print job manager based on CLI options
    {
        PjPrinterType ptype =
            (config.printerType == PRINTER_ESCP) ? PJ_PRINTER_ESCP : PJ_PRINTER_TEXT;
        PjOutputFormat pfmt =
            (config.printFormat == PRINT_FORMAT_PDF) ? PJ_FORMAT_PDF : PJ_FORMAT_TXT;
        const char *print_dir = config.printDir ? config.printDir : "./prints";
        print_job = pj_create(ptype, pfmt, print_dir);
    }

    // Screen: Line Printer (output only, file-based)
    Device *printer = devmgr_get_device_by_address(0430);
    if (printer)
    {
        vscreen_init(&screens[screen_count], "Line Printer", printer, 132, false);
        dev_set_character_output(printer, printer_output_handler);
        screen_count++;
    }

    // Screen: Paper Tape Punch (output only, file-based)
    Device *ptw = devmgr_get_device_by_address(0410);
    s_ptw = ptw;
    if (ptw)
    {
        vscreen_init(&screens[screen_count], "Paper Tape Punch", ptw, 80, false);
        dev_set_character_output(ptw, paper_tape_writer_output_handler);
        screen_count++;
    }

    // Screen: Log messages (output only, no device)
    vscreen_init(&screens[screen_count], "Log", NULL, 120, false);
    log_screen_index = screen_count;
    screen_count++;
    // Interactive: log lines go to the Log screen (Alt+N), never over a guest
    // terminal. --pipe: keep the default stderr sink, so an automation driver
    // gets them on stderr as it did the old --smd-debug / --scsi-debug output.
    if (!config.pipeMode)
    {
        log_set_sink(log_screen_handler, NULL);
    }

    // Load paper tape file if specified on command line
    Device *ptr = devmgr_get_device_by_address(0400);
    if (ptr && config.tapeFile)
    {
        load_paper_tape_file(ptr, config.tapeFile);
    }

    // Start telnet server if enabled (after all VScreen setup so origOutput is set)
#if !defined(__EMSCRIPTEN__)
    if (config.telnetEnabled && !telnet_server_setup(terminal, extra_terminals, 7) &&
        config.telnetConsole)
    {
        // Telnet is the only way in: do not run on with a console nobody can reach.
        fprintf(stderr, "nd100x: --telnet-console: the telnet server cannot start on port %d\n",
                config.telnetPort);
        nd100x_cleanup();
        return EXIT_FAILURE;
    }
#endif

    if (config.debuggerEnabled && !config.debuggerNoPause)
    {
        cpu_set_run_mode(CPU_PAUSED);
    }

    // Initialize the menu state machine
    menu_init(&menu_state, screens, screen_count, &active_screen);

    // Run the interactive shell if enabled
    if (config.shellEnabled)
    {
        // The machine setup put the tty in cbreak/raw mode (VMIN=0,VTIME=0) for
        // the emulated terminal - in that mode read() returns instantly with no
        // bytes, so the shell's fgets/readline would see immediate EOF and quit.
        // The shell is a line-oriented REPL, so run it in cooked/canonical mode
        // (echo + line editing), the same way the nd500x monitor does. Restore
        // cbreak afterwards is unnecessary because we exit right after.
        ndlib_unsetcbreak();
        stdout_set_buffering(_IOLBF);
        printf("\n=== ND-100 Interactive Shell Mode ===\n");
        nd100x_shell_set_radix((nd_radix)config.consoleRadix);
        // Shell mode, and only shell mode: the program runs with no SINTRAN, so its MON
        // instructions go to ndmonlib (nd100x_ndmon.c). Its terminal bytes go out through the
        // console terminal, the same path SINTRAN's output takes (screen and telnet). The files
        // root is nd100_root, the users root the shell lists programs from.
        if (!nd100x_ndmon_enable(ndmon_console_write, terminal, config.nd100Root, NULL))
        {
            printf("Note: built without ndmonlib - a monitor call stops the program.\n");
        }
        if (config.monLogFile && nd100x_ndmon_call_log(config.monLogFile) != 0)
        {
            fprintf(stderr, "nd100x: cannot write the --mon-log file %s\n", config.monLogFile);
            exit(1);
        }
        nd100x_ndmon_set_input(ndmon_console_read, ndmon_console_char_available, ndmon_console_input_ended,
                               ndmon_console_peek);
        terminal_set_input_listener(terminal, ndmon_console_byte_landed, NULL);
        // The shell reads its command lines from stdin with fgets, and the program it starts reads
        // the same stdin through the keyboard (read() on the file descriptor). A buffered fgets
        // would take a whole block of a piped or redirected stdin, and the lines meant for the
        // program would be gone; unbuffered, it takes its own line and nothing more.
        setvbuf(stdin, NULL, _IONBF, 0);
        nd100x_shell_set_typed_ahead(ndmon_shell_typed_ahead, terminal);
        nd100x_shell_set_stop(&s_hangup);
        int shell_result = nd100x_shell_run(config.nd100Root, config.scriptPath);
        if (shell_result == SHELL_RESULT_RUN)
        {
            // RUN-PROGRAM loaded an image and armed the CPU (gPC=STARTADDR,
            // CPU_RUNNING). Restore cbreak/raw + unbuffered stdout for the
            // emulated terminal, then fall through to the normal machine run
            // loop below so the program executes with the full terminal I/O,
            // menu and telnet plumbing. When the program has ended the shell
            // goes on (nd100x_shell_continue).
            ndlib_setcbreak();
            stdout_set_buffering(_IONBF);
            // (fall through - do NOT return)
        }
        else
        {
            if (shell_result < 0)
            {
                fprintf(stderr, "Shell exited with error\n");
            }
            // EXIT / EOF: leave the terminal in cooked mode on the way out.
            if (!s_caught_signal)
            {
                return EXIT_SUCCESS;
            }
            // SIGINT or SIGTERM: the ordered end below (telnet, debugger, machine).
        }
    }

    // "Booting from ..." line until the guest first prints on the console.
    if (config.bootStatus && !config.pipeMode && !config.shellEnabled)
    {
        char boot_text[96];
        boot_status_describe(boot_text, sizeof(boot_text));
        boot_status_start(boot_text);
    }

    // Run the machine until it stops
    CPURunMode run_mode = cpu_get_run_mode();

    if (config.shellEnabled && s_hangup)
    {
        // The end was asked for at the shell's prompt, or before a program began: nothing runs.
    }
    else if (config.shellEnabled)
    {
        // Shell mode: the program runs through the run library, with this front end's work
        // between slices (host_tick). A stop notice of a monitor call comes back in the result
        // and goes to stderr, where the glue wrote it before.
        for (;;)
        {
            Nd100RunRequest req;
            memset(&req, 0, sizeof req);
            req.tick = host_tick;
            req.stop_flag = &s_hangup;
            Nd100RunResult res;
            (void)nd100_run_execute(&req, &res);
            if (res.text[0])
            {
                fputs(res.text, stderr);
                fflush(stderr);
            }
            if (res.dump.name[0])
            {
                fprintf(stderr, "[DUMP] %s\n", res.dump.name);
            }
            else if (res.dump.why[0])
            {
                fprintf(stderr, "[DUMP] none: %s\n", res.dump.why);
            }
            if (s_hangup)
            {
                break;
            }
            // The program started another one through 70B and ended; that one is loaded with
            // RUN-PROGRAM's loader and the machine runs on.
            const bool next_pending = nd100x_shell_next_pending() != 0;
            if (next_pending && nd100x_shell_start_next() == SHELL_RESULT_RUN)
            {
                continue;
            }
            // A program's end (MON 0B) and every stop of it come with a text: back to the prompt,
            // as under SINTRAN III. The end of the machine (the F12 menu, the debugger, a CPU
            // stopped by WAIT or HALT) has none and ends nd100x with the exit code, as without
            // a shell.
            if (!res.text[0] && !next_pending)
            {
                break;
            }
            ndlib_unsetcbreak();
            stdout_set_buffering(_IOLBF);
            // SINTRAN III gives CR LF before its "@" after every program, also when the program
            // ended its own last line: then an empty line shows (lane 2, nd-lang
            // docs/measurements/shell-mode-oracle-2026-12-11.md section 6: "98.750\r\n@" after a
            // last OUTPUT without $, "\r\n\r\n@" after one with $).
            printf("\r\n");
            s_ndmon_at_line_start = true;
            const int shell_result = nd100x_shell_continue();
            if (shell_result != SHELL_RESULT_RUN)
            {
                if (shell_result < 0)
                {
                    fprintf(stderr, "Shell exited with error\n");
                }
                break;
            }
            ndlib_setcbreak();
            stdout_set_buffering(_IONBF);
        }
    }
    else
    {
        while (run_mode != CPU_SHUTDOWN && !s_hangup)
        {
            machine_run(5000);
            run_mode = cpu_get_run_mode();
            host_tick(NULL);
        }
    }

    boot_status_done();

    if (s_caught_signal)
    {
        printf("\nCaught signal %d (Ctrl-C). Cleaning up...\n", (int)s_caught_signal);
        machine_stop();
    }

    // Flush any pending output before shutdown
    if (print_job)
    {
        pj_destroy(print_job);
        print_job = NULL;
    }
    if (ptw)
    {
        flush_tape_writer(ptw);
    }

    // Stop telnet server before VScreen cleanup
#if !defined(__EMSCRIPTEN__)
    if (telnet_server)
    {
        telnet_stop(telnet_server);
        telnet_destroy(telnet_server);
        telnet_server = NULL;
    }
#endif

    // Cleanup VScreens
    for (int i = 0; i < screen_count; i++)
    {
        vscreen_destroy(&screens[i]);
    }

#ifdef WITH_DEBUGGER
    // Stop the debugger server gracefully (if its still running)
    debugger_stop_thread();
#endif

    if (g_disasm)
    {
        disasm_dump();
    }

    dump_stats();
    nd100x_cleanup();

    // exit with A register value from WAIT instruction
    return s_hangup ? EXIT_SUCCESS : (g_cpu_exit_code);
}
