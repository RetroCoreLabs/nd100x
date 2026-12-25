/*
 * machine.c - Machine setup and run loop: drives, devices, boot and stop.
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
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
#include <inttypes.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>

#include <pthread.h>
#include <unistd.h>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

#include "machine_types.h"
#include "machine_protos.h"

#include "../devices/devices_types.h"
#include "../devices/devices_protos.h"
#include "../devices/papertape/device_paper_tape.h" /* --boot=tape mounts the remainder */

#include "../ndlib/ndlib_types.h"
#include "../ndlib/ndlib_protos.h"
#include "../ndlib/gunzip.h"   /* nd_gunzip: .img.gz images from the software archive */
#include "../ndlib/floppydb.h" /* online floppy/disk catalog (machine_floppy_mount_catalog) */

#ifndef _WIN32
#include "../../external/libsymbols/include/symbols.h"
#include "../../external/libsymbols/include/aout.h"
#endif


// Global arrays for mounted drive information
MountedDriveInfo_t *g_floppy_drives = NULL;
MountedDriveInfo_t *g_smd_drives = NULL;
// Winchester (ST506/8 inch, cards 3041/3038). TWO units per disk system:
// ND-11.015.01 sec 3.1 and the single unit bit (control word b9).
static MountedDriveInfo_t *s_wd_drives = NULL;
static MountedDriveInfo_t *s_scsi_drives = NULL;


/* Must stay index-aligned with BOOT_TYPE in machine_types.h.
 * "prog" was missing, which shifted every entry from BOOT_FLOPPY on:
 * boot_type_str[BOOT_FLOPPY] printed "smd". */
const char *g_boot_type_str[] = {"none", "bpun", "aout", "bp",   "prog", "floppy",
                                 "smd",  "scsi", "cdc",  "tape", "wd"};


// Initialize drive arrays. Returns 0, or -1 if memory ran out (the arrays
// that were allocated stay allocated; cleanup_drive_arrays() frees them).
int machine_init_drive_arrays(void)
{
    if (!g_floppy_drives)
    {
        g_floppy_drives = calloc(3, sizeof(MountedDriveInfo_t));
    }
    if (!g_smd_drives)
    {
        g_smd_drives = calloc(4, sizeof(MountedDriveInfo_t));
    }
    if (!s_scsi_drives)
    {
        s_scsi_drives = calloc(SCSI_MAX_UNITS, sizeof(MountedDriveInfo_t));
    }
    if (!s_wd_drives)
    {
        s_wd_drives = calloc(2, sizeof(MountedDriveInfo_t));
    }
    if (!g_floppy_drives || !g_smd_drives || !s_scsi_drives || !s_wd_drives)
    {
        return -1;
    }
    return 0;
}

// Clean up drive arrays
static void cleanup_drive_arrays(void)
{
    if (g_floppy_drives)
    {
        free(g_floppy_drives);
        g_floppy_drives = NULL;
    }
    if (g_smd_drives)
    {
        free(g_smd_drives);
        g_smd_drives = NULL;
    }
    if (s_scsi_drives)
    {
        free(s_scsi_drives);
        s_scsi_drives = NULL;
    }
    if (s_wd_drives)
    {
        free(s_wd_drives);
        s_wd_drives = NULL;
    }
}

// Map a drive type to its mounted-drive array and unit count.
// Returns NULL for an unknown drive type, or if the array is not allocated.
// This is the single place that knows the per-type array layout - callers must
// not re-derive it, or a new drive type silently aliases onto another one.
static MountedDriveInfo_t *drives_for_type(DRIVE_TYPE drive_type, int *max_units)
{
    MountedDriveInfo_t *drives = NULL;
    int units = 0;

    switch (drive_type)
    {
    case DRIVE_SMD:
        drives = g_smd_drives;
        units = 4; // SMD has units 0-3
        break;
    case DRIVE_FLOPPY:
        drives = g_floppy_drives;
        units = 3; // Floppy has units 0-2
        break;
    case DRIVE_SCSI:
        drives = s_scsi_drives;
        units = SCSI_MAX_UNITS; // SCSI targets are IDs 0-6 (7 is the controller)
        break;
    case DRIVE_WINCHESTER:
        drives = s_wd_drives;
        units = 2; // Winchester has units 0-1 (one unit-select bit)
        break;
    default:
        break;
    }

    if (max_units)
    {
        *max_units = units;
    }
    return drives;
}

// Human-readable drive type, for log messages.
static const char *drive_type_name(DRIVE_TYPE drive_type)
{
    switch (drive_type)
    {
    case DRIVE_SMD:
        return "SMD";
    case DRIVE_FLOPPY:
        return "floppy";
    case DRIVE_SCSI:
        return "SCSI";
    case DRIVE_WINCHESTER:
        return "Winchester";
    default:
        return "unknown";
    }
}

// Map a device type to its drive type. Returns false if the device is not a
// block device this machine layer knows how to back with an image.
static bool drive_type_for_device(const Device *device, DRIVE_TYPE *drive_type)
{
    if (!device || !drive_type)
    {
        return false;
    }

    switch (device->type)
    {
    case DEVICE_TYPE_DISC_SMD:
        *drive_type = DRIVE_SMD;
        return true;
    case DEVICE_TYPE_DISC_SCSI:
        *drive_type = DRIVE_SCSI;
        return true;
    case DEVICE_TYPE_DISC_WINCHESTER:
        *drive_type = DRIVE_WINCHESTER;
        return true;
    case DEVICE_TYPE_FLOPPY_PIO:
    case DEVICE_TYPE_FLOPPY_DMA:
        *drive_type = DRIVE_FLOPPY;
        return true;
    default:
        return false;
    }
}

// Returns 0, or -1 if the machine could not be set up (out of memory).
int machine_init(bool debugger_enabled, int debugger_port)
{

    // Initialize drive arrays
    if (machine_init_drive_arrays() != 0)
    {
        LOG(LOG_CAT_MACHINE, LOG_ERROR, "machine_init: out of memory for the drive tables\n");
        return -1;
    }

    // Initialize the CPU
    cpu_init(debugger_enabled, debugger_port);

    // Initialize the CPU debugger (if enabled, starts the debugger thread)
    if (cpu_init_debugger() != 0)
    {
        LOG(LOG_CAT_MACHINE, LOG_ERROR,
            "machine_init: the debugger is enabled, but no debugger was installed (debugger_install)\n");
        return -1;
    }

    // Initialize IO devices
    if (io_init() != 0)
    {
        LOG(LOG_CAT_MACHINE, LOG_ERROR, "machine_init: device manager could not be set up\n");
        return -1;
    }

    // Set the CPU to RUN mode
    cpu_set_run_mode(CPU_RUNNING);
    return 0;
}

void machine_add_hdlc(int device_num, bool is_server, const char *address, int port)
{
    bool success = devmgr_add_hdlc_device_with_config(device_num, is_server, address, port);
    if (success)
    {
        if (is_server)
        {
            LOG(LOG_CAT_MACHINE, LOG_INFO, "HDLC %d added (server mode on port %d)\n", device_num,
                port);
        }
        else
        {
            LOG(LOG_CAT_MACHINE, LOG_INFO, "HDLC %d added (client mode to %s:%d)\n", device_num,
                address, port);
        }
    }
    else
    {
        LOG(LOG_CAT_MACHINE, LOG_ERROR, "Failed to add HDLC device %d\n", device_num);
    }
}

void machine_add_hdlc_serial(int device_num, const char *device, int baud)
{
    if (devmgr_add_hdlc_serial_device(device_num, device, baud))
    {
        LOG(LOG_CAT_MACHINE, LOG_INFO, "HDLC %d added (serial port %s at %d baud)\n", device_num,
            device, baud);
    }
    else
    {
        LOG(LOG_CAT_MACHINE, LOG_ERROR, "Failed to add HDLC device %d\n", device_num);
    }
}

void machine_cleanup(void)
{
    cpu_cleanup();
    io_destroy();

    // Unmount all drives to prevent memory leaks

    // Unmount all floppy drives
    if (g_floppy_drives)
    {
        for (int i = 0; i < 3; i++)
        {
            if (g_floppy_drives[i].name[0] != '\0')
            {
                machine_unmount_drive(DRIVE_FLOPPY, i);
            }
        }
    }

    // Unmount all SMD drives
    if (g_smd_drives)
    {
        for (int i = 0; i < 4; i++)
        {
            if (g_smd_drives[i].name[0] != '\0')
            {
                machine_unmount_drive(DRIVE_SMD, i);
            }
        }
    }

    // Unmount all Winchester drives
    if (s_wd_drives)
    {
        for (int i = 0; i < 2; i++)
        {
            if (s_wd_drives[i].name[0] != '\0')
            {
                machine_unmount_drive(DRIVE_WINCHESTER, i);
            }
        }
    }

    // Unmount all SCSI drives
    if (s_scsi_drives)
    {
        for (int i = 0; i < SCSI_MAX_UNITS; i++)
        {
            if (s_scsi_drives[i].name[0] != '\0')
            {
                machine_unmount_drive(DRIVE_SCSI, i);
            }
        }
    }

    // Clean up drive arrays
    cleanup_drive_arrays();
}


/// @brief Do NOT call from debugger thread
/// @param ticks Number of ticks to run the CPU. Use -1 for infinite.
void machine_run(int ticks)
{
    // Run the CPU until it stops but also handle debugger requests
    while (cpu_get_run_mode() != CPU_SHUTDOWN)
    {
        ticks = cpu_run(ticks);

        // Check if DAP adapter has requested a pause
        if (gDebuggerEnabled)
        {
            if (cpu_get_debugger_request_pause())
            {
                if (!cpu_get_debugger_control_granted())
                {
                    cpu_set_debugger_control_granted(true);
                }
#ifndef __EMSCRIPTEN__
                // A DAP command is in flight and owns the CPU: do not execute
                // instructions while it works; park briefly and return so the
                // main loop keeps servicing keyboard/timeouts until released.
                sleep_ms(1);
#endif
                return;
            }

#ifdef __EMSCRIPTEN__
            /* WASM: if debugger has control, exit immediately to avoid
               busy-looping in single-threaded environment */
            if (cpu_get_debugger_control_granted())
            {
                return;
            }
#endif
            // Free-running with the debugger enabled: deliberately NO sleep.
            // The old unconditional sleep_ms(100) after every 5000-instruction
            // batch capped the whole --debugger session at 5000/0.1s = ~50k
            // instructions/s (the "DAP tax"): a debugger-attached TSS read its
            // 50 Hz KLOK at 4.9 Hz because 50000/10550 = 4.74.
        }

        // Without the debugger too: a program it has left stays stopped when it was
        if ((cpu_get_run_mode() == CPU_PAUSED) || (cpu_get_run_mode() == CPU_BREAKPOINT))
        {
#ifndef __EMSCRIPTEN__
            sleep_ms(1); // idle politely while stopped in the debugger
#endif
            return; // exit back to main loop to handle keyboard input
        }

        if (ticks == 0)
        {
            return; // No more ticks to run
        }
    }
}

void machine_stop(void)
{
    // Stop the CPU
    cpu_set_run_mode(CPU_STOPPED);
}


/*
 *
 *
 *  CONFIGURATION HANDLING
 *
 *
 */

static BOOT_TYPE s_boot_type; /* Variable holding the way we should boot up the emulator */

void machine_setdefaultconfig(void)
{
    // Set default configuration
    s_boot_type = BOOT_SMD;
    g_start_addr = 0;
    g_disasm = 0;
}


/*
 *
 *
 *  BOOT HANDLING
 *
 *
 */


/// @brief Callback function to write to memory. Used by aout loader.
/// @param address Address to write to
/// @param value Value to write
void write_memory(uint32_t address, uint16_t value)
{
    // Write the value to physical memory at the given address
    mms_write_physical_memory((int)address, value, false);
    if (g_disasm && address <= 0xFFFF)
    {
        disasm_addword((uint16_t)address, value);
    }
}


void machine_mount_floppy(const char *image_file, int unit)
{
    const char *floppy_img = image_file ? image_file : "FLOPPY.IMG";

    // if file exists  mount it
    FILE *ftmp = fopen(floppy_img, "rb");
    if (ftmp)
    {
        fclose(ftmp);
        machine_mount_drive(DRIVE_FLOPPY, unit, "md5-unknown", "Boot Floppy", "Boot floppy image",
                            floppy_img);
    }
}

/*
 * Runtime floppy HOT-SWAP for automation (the "operator inserts disk 2" step).
 * Ejects whatever is on floppy `unit` (0-2) and mounts `path`; a NULL/empty path
 * ejects only. Safe to call while the machine is running - the DMA/PIO floppy
 * re-reads size + blocks via the machine_block_* callbacks on the next command,
 * so the guest sees the new disk as soon as it issues its next floppy read
 * (which is exactly what an installer does after its "insert next disk" prompt).
 * Returns 0 = ok, -1 = bad unit, -2 = image file could not be opened.
 */
int machine_floppy_swap(int unit, const char *path)
{
    if (unit < 0 || unit >= 3)
    {
        return -1; /* floppy units 0-2 */
    }

    if (machine_is_mounted(DRIVE_FLOPPY, unit))
    {
        machine_unmount_drive(DRIVE_FLOPPY, unit); /* eject: closes the old FILE* */
    }

    if (path == NULL || path[0] == '\0')
    {
        return 0; /* eject only */
    }

    FILE *probe = fopen(path, "rb"); /* verify before we commit */
    if (!probe)
    {
        return -2;
    }
    fclose(probe);

    machine_mount_drive(DRIVE_FLOPPY, unit, "md5-unknown", "Floppy", "Hot-swapped floppy", path);
    return 0;
}

/*
 * Mount a disk FROM THE ONLINE CATALOG (catalog/floppies.json of the
 * RetroCoreLabs/norskdata-software-archive GitHub repository)
 * onto `unit`, hot-swapping exactly like machine_floppy_swap() - the same eject +
 * mount_drive() path the F12 browser uses, so an installer's "insert next disk"
 * step can be driven straight from the catalog.
 *
 * `selector` is one of:
 *    "md5:<hash>"  - the UNIQUE image hash (always resolves to one image).
 *    "dir:<name>"  - the SINTRAN "Directory name". This MAY match several image
 *                    versions; we log every match as {directory name, filesystem
 *                    image size, md5} to stderr and mount the FIRST, so the caller
 *                    can then pin a specific version by its md5.
 *    "<token>"     - bare: tried as an md5 first, then as a directory name.
 *
 * The catalog is loaded on first use (fresh cache, else download, else stale
 * cache). The image itself is the remote images/<md5>/<file>.img.gz, fetched by
 * mount_drive via download_file() (WinHTTP on Windows, libcurl on Linux, BSD
 * and macOS) and decompressed there. On WASM and RISC-V the download is a stub
 * and this returns -4 (resolve the md5 here, fetch the image out of band, then
 * machine_floppy_swap() the local file instead).
 *
 * The drive TYPE (floppy vs SMD) comes from the catalog entry, so `unit` is
 * range-checked against that type (floppy 0-2, SMD 0-3).
 *
 * Returns: 0 ok, -1 bad unit, -2 not found, -3 catalog unavailable, -4 mount failed.
 */
int machine_floppy_mount_catalog(int unit, const char *selector)
{
    if (!selector || !selector[0])
    {
        return -2;
    }

    // Load the catalog once (idempotent - a prior F12 browse leaves it loaded).
    if (floppydb_count() == 0)
    {
        if (floppydb_load(false) <= 0)
        {
            LOG(LOG_CAT_MACHINE, LOG_WARN,
                "[catalog] no catalog available (offline / no cache / no HTTP client)\n");
            return -3;
        }
    }

    const FloppyDbEntry *entry = NULL;
    if (strncasecmp(selector, "md5:", 4) == 0)
    {
        entry = floppydb_find_md5(selector + 4);
    }
    else if (strncasecmp(selector, "dir:", 4) == 0)
    {
        const FloppyDbEntry *hits[32];
        int n = floppydb_find_directory(selector + 4, hits, 32);
        if (n > 1)
        {
            // Ambiguous: log the full disambiguation set, then take the first.
            LOG(LOG_CAT_MACHINE, LOG_WARN,
                "[catalog] '%s' is ambiguous - %d images match (mounting the first):\n",
                selector + 4, n);
            int show = (n < 32) ? n : 32;
            for (int i = 0; i < show; i++)
            {
                LOG(LOG_CAT_MACHINE, LOG_WARN, "    - dir='%s' size=%ld pages md5=%s\n",
                    hits[i]->directory_name, hits[i]->filesystem_pages, hits[i]->md5);
            }
            LOG(LOG_CAT_MACHINE, LOG_WARN, "    (pin a specific image with md5:<hash>)\n");
        }
        if (n > 0)
        {
            entry = hits[0];
        }
    }
    else
    {
        entry = floppydb_find_md5(selector); // bare token: md5 first...
        if (!entry)
        { // ...then directory name.
            const FloppyDbEntry *hits[1];
            if (floppydb_find_directory(selector, hits, 1) > 0)
            {
                entry = hits[0];
            }
        }
    }

    if (!entry)
    {
        LOG(LOG_CAT_MACHINE, LOG_ERROR, "[catalog] not found: %s", selector);
        return -2;
    }

    // Map the ndlib is_smd flag to the machine's DRIVE_TYPE, then range-check the unit.
    DRIVE_TYPE dt = entry->is_smd ? DRIVE_SMD : DRIVE_FLOPPY;
    int max_units = entry->is_smd ? 4 : 3;
    if (unit < 0 || unit >= max_units)
    {
        return -1;
    }

    char url[256];
    floppydb_image_url(entry, url, sizeof(url));

    if (machine_is_mounted(dt, unit))
    {
        machine_unmount_drive(dt, unit); // eject the old disk first
    }

    machine_mount_drive(dt, unit, entry->md5, entry->name, "Catalog mount", url);

    // mount_drive() is void and bails silently if the download failed; isMounted()
    // is the reliable success signal (is_mounted is set only after a real load).
    if (!machine_is_mounted(dt, unit))
    {
        LOG(LOG_CAT_MACHINE, LOG_ERROR, "[catalog] mount FAILED (download failed? offline?): %s\n", url);
        return -4;
    }
    LOG(LOG_CAT_MACHINE, LOG_INFO, "[catalog] mounted %s '%s' as %s unit %d (md5 %s)\n",
        entry->is_smd ? "SMD" : "FLOPPY", entry->name, entry->is_smd ? "SMD" : "floppy", unit,
        entry->md5);
    return 0;
}


void machine_mount_smd(const char *image_file, int unit)
{
    char path[256];
    snprintf(path, sizeof(path), "SMD%d.IMG", unit);

    const char *smd_img = image_file ? image_file : path;

    // if file exists  mount it
    FILE *ftmp2 = fopen(smd_img, "rb");
    if (ftmp2)
    {
        fclose(ftmp2);
        if (unit == 0)
        {
            machine_mount_drive(DRIVE_SMD, unit, "md5-unknown", "Boot SMD", "Boot SMD image",
                                smd_img);
        }
        else
        {
            machine_mount_drive(DRIVE_SMD, unit, "md5-unknown", "DATA SMD", "DATA SMD image",
                                smd_img);
        }
    }
}


/* Mount a Winchester image on the given unit (0 or 1).
 *
 * ND-11.015.01 sec 3.1: a disk system has TWO units, and the control word
 * carries the unit in a single bit (b9), so the unit range is a hardware
 * property rather than a configuration choice.
 */
void machine_mount_winchester(const char *image_file, int unit)
{
    char path[256];
    snprintf(path, sizeof(path), "WD%d.IMG", unit);

    const char *wd_img = image_file ? image_file : path;

    /* if the file exists, mount it */
    FILE *ftmp = fopen(wd_img, "rb");
    if (ftmp)
    {
        fclose(ftmp);
        if (unit == 0)
        {
            machine_mount_drive(DRIVE_WINCHESTER, unit, "md5-unknown", "Boot Winchester",
                                "Boot Winchester image", wd_img);
        }
        else
        {
            machine_mount_drive(DRIVE_WINCHESTER, unit, "md5-unknown", "DATA Winchester",
                                "DATA Winchester image", wd_img);
        }
    }
}


/* Mount a SCSI target image on the given unit (SCSI ID 0-6; ID 7 is the
 * ND-3201/3204 controller itself and is never a target).
 *
 * The unit's device type (hdd/tape/cdrom/floppy) is NOT needed here - it only
 * decides which SCSI target class the controller instantiates, and is passed
 * separately to DeviceManager_AddSCSIDevice_WithConfig(). The block offset math
 * in machine_block_read/write uses device->blockSizeBytes, not the mount's
 * block_size, so the mount stays type-agnostic.
 */
void machine_mount_scsi(const char *image_file, int unit)
{
    char path[256];
    snprintf(path, sizeof(path), "SCSI%d.IMG", unit);

    const char *scsi_img = image_file ? image_file : path;

    // if file exists mount it
    FILE *ftmp = fopen(scsi_img, "rb");
    if (ftmp)
    {
        fclose(ftmp);
        if (unit == 0)
        {
            machine_mount_drive(DRIVE_SCSI, unit, "md5-unknown", "Boot SCSI", "Boot SCSI image",
                                scsi_img);
        }
        else
        {
            machine_mount_drive(DRIVE_SCSI, unit, "md5-unknown", "DATA SCSI", "DATA SCSI image",
                                scsi_img);
        }
    }
    else
    {
        // Unlike floppy/SMD there is no automount for SCSI - the unit was asked
        // for explicitly on the command line, so a missing image is an error
        // worth reporting rather than a silently absent drive.
        LOG(LOG_CAT_MACHINE, LOG_ERROR, "Error: SCSI unit %d image '%s' could not be opened\n",
            unit, scsi_img);
    }
}


// As a default, mount floppy and SMD drives (IF they exists)
void machine_auto_mount_drives(void)
{
    // Automount floppy if file "FLOPPY.IMG" exists
    if (!machine_is_mounted(DRIVE_FLOPPY, 0))
    {
        machine_mount_floppy(NULL, 0);
    }

    // Automount SMD files
    for (int i = 0; i < 4; i++)
    {
        if (!machine_is_mounted(DRIVE_SMD, i))
        {
            machine_mount_smd(NULL, i);
        }
    }
}

/* --boot=tape: boot an octal-ASCII leader tape from the paper-tape reader.
 *
 * This is the front-panel tape load: the leader part of the tape is octal
 * ASCII of the form "<addr>/" then one "<word> CR LF" per word (each word
 * DEPOSITED at the running location counter) and finally "<addr>!" - jump
 * to that address. Everything AFTER the '!' is left MOUNTED on the
 * paper-tape reader at address 0400, exactly like the physical tape that
 * stays in the reader: the just-started program reads the binary part of
 * the tape from the device itself.
 *
 * This is what a NORD TSS "CDBIN" distribution tape needs: its )8DUMP
 * header (TSS source TSS3.SYMB:191-235 / TDUMP.SYMB) is HLOAD in ASCII,
 * then TBOOT/HDKOP as raw binary that HLOAD reads from the reader, then
 * disc-tagged load blocks that TBOOT writes to the system disc. The
 * BOOT_BPUN path cannot load such a tape: it parses the ASCII part as
 * metadata only and expects a framed binary block after the '!'.
 *
 * Bytes are masked to 7 bits (punched parity); NUL leader/trailer bytes
 * and LF are ignored. Returns the '!' start address, or -1 on error.     */
/* Read a whole tape file into a malloc'd buffer; *len_out gets its size.
 * Returns NULL (after logging why) if the file cannot be opened, is empty,
 * or cannot be read. The caller frees the buffer. */
static uint8_t *read_whole_file(const char *path, int64_t *len_out)
{
    FILE *f = fopen(path, "rb");
    if (!f)
    {
        LOG(LOG_CAT_MACHINE, LOG_ERROR, "Failed to open tape file '%s': %s\n", path,
            strerror(errno));
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    int64_t len = ftell(f);
    rewind(f);
    if (len <= 0)
    {
        fclose(f);
        LOG(LOG_CAT_MACHINE, LOG_ERROR, "Tape file '%s' is empty\n", path);
        return NULL;
    }
    uint8_t *data = (uint8_t *)malloc((size_t)len);
    if (!data || fread(data, 1, (size_t)len, f) != (size_t)len)
    {
        fclose(f);
        free(data);
        LOG(LOG_CAT_MACHINE, LOG_ERROR, "Cannot read tape file '%s'\n", path);
        return NULL;
    }
    fclose(f);
    *len_out = len;
    return data;
}

static int tape_leader_load(const char *path, bool verbose)
{
    int64_t len = 0;
    uint8_t *data = read_whole_file(path, &len);
    if (!data)
    {
        return -1;
    }

    uint16_t acc = 0;
    uint16_t loc = 0;
    uint16_t lo = 0xFFFF;
    uint16_t hi = 0;
    int have = 0;
    int start = -1;
    int words = 0;
    int64_t i;
    for (i = 0; i < len; i++)
    {
        int c = data[i] & 0x7F;
        if (c >= '0' && c <= '7')
        {
            acc = (uint16_t)((acc << 3) | (uint16_t)(c - '0'));
            have = 1;
        }
        else if (c == '/')
        {
            if (have)
            {
                loc = acc;
            }
            acc = 0;
            have = 0;
        }
        else if (c == 015) /* CR: deposit the pending word */
        {
            if (have)
            {
                mms_write_physical_memory((int)loc, acc, false);
                if (loc < lo)
                {
                    lo = loc;
                }
                if (loc > hi)
                {
                    hi = loc;
                }
                loc++;
                words++;
            }
            acc = 0;
            have = 0;
        }
        else if (c == '!')
        {
            start = have ? (int)acc : (int)loc;
            i++; /* the tape rests just after '!' */
            break;
        }
        /* NUL leader, LF and anything else: the leader ignores it */
    }
    if (start < 0)
    {
        free(data);
        LOG(LOG_CAT_MACHINE, LOG_ERROR, "Tape '%s' has no '!' start marker in its ASCII leader\n",
            path);
        return -1;
    }

    /* leave the rest of the tape in the reader for the started program */
    Device *reader = devmgr_get_device_by_address(0400);
    if (reader != NULL && i < len)
    {
        ptr_load_tape(reader, data + i, (size_t)(len - i));
    }
    else if (reader == NULL)
    {
        LOG(LOG_CAT_MACHINE, LOG_WARN,
            "Warning: no paper-tape reader at 0400 - tape remainder "
            "not mounted\n");
    }

    if (verbose)
    {
        LOG(LOG_CAT_MACHINE, LOG_INFO,
            "Tape leader: %d words deposited at %06o-%06o, start %06o, "
            "%" PRId64 " bytes left in the reader\n",
            words, lo, hi, (unsigned)start, len - i);
    }
    free(data);
    return start;
}

/*
 * Put Bank 2 of a 2-bank :PROG behind the alternative page table and turn paging on,
 * as SINTRAN III gives a two-bank background program its two page tables.
 *
 * What SINTRAN does, and where it is written:
 *  - Page table 1 (UPITN, "users normal PIT") holds a background program's segments and
 *    page table 2 (UPITA, "users alternate PIT") is "a second table for the same program":
 *    NDInsight SINTRAN/OS/30-SYSTEM-SEGMENTS-AND-PAGE-TABLES-BY-RELEASE.md section 1, from
 *    the K release information 10.3 and M 17.2 / N 18.2.
 *  - "Background programs will get page table 2" as the alternative table: MON 33B
 *    AltPageTable, SINTRAN III Monitor Calls ND-860228.2 page 76.
 *  - P-relative references go through PT, all other references (X, B, indirect) through
 *    APT, but only when status bit 0 (PTM) is 1: ND-100 Functional Description
 *    ND-06.015.02 section 3.3.2 ("The alternative page table is used if the memory
 *    reference is not P relative and status bit 0 (PTM) is 1") and the example on its
 *    page 114 (PCR with PT and APT fields, PTM = 1, data through APT).
 *  - "User programs are operated in ring 0": ND-110 Functional Description ND-06.026.1
 *    (NDInsight line 3748).
 *  - MON 33B "sets bit 0 in the status register to 1" (Monitor Calls page 76), but on lane 2 it
 *    does not: STS bit 0 was 0 at the word after MON 33B (probes P33A, P33B, PED-ENG-J, nd-lang
 *    docs/measurements/lane-c-round5-2026-12-14.md). It sets APT = 2 only (mms_alt_page_table).
 *
 *  - A 2-bank :PROG starts with PTM 1, so its data references go to Bank 2 from its first
 *    instruction. Measured on lane 2 (SINTRAN III VSX/500 L on nd100x, nd-lang probe PTMT,
 *    docs/measurements/test-system-layout-2026-12-13.md, lane C round 4): LDA ,X of word
 *    2000B gave Bank 2's word before MON 33B as after it. PLANC-100-C clears PTM itself
 *    (BSET ZRO SSPTM) and gives MON 34B before its first X-relative read. A 1-bank program
 *    and a :BPUN start with PTM 0 and APT = PT = 1 (measured, round 5, same document).
 *
 * Inferred, not read from SINTRAN (2BDBRECOVER, the routine that does this in SINTRAN,
 * is not carved; prog-fileformat.md 2.1):
 *  - Bank 1 stays where the loader put it (physical = virtual, page table 1 maps page n
 *    to page n); Bank 2 is at phys_base. SINTRAN takes the pages from its own memory map.
 *  - The PCR is written with the 4-table field layout (PT bits 10:9, APT bits 8:7, ND-100
 *    FD 3.3.2, PCR format); that selects tables 1 and 2 on both MMS types. SINTRAN K and
 *    later use the 16-table layout (Monitor Calls RT description INIPRI: PT 14:11, APT 10:7,
 *    bit 2 set), which names the same two tables.
 *  - Only the current program level's PCR is set; SINTRAN starts a background program on
 *    level 1 (INIPRI "interrupt level (always = 1)"), the shell runs on the level it is on.
 *
 * image_file NULL: no file with a Bank 2 (a :BPUN, which SINTRAN places in the same background
 * segment); the 64K words behind page table 2 are zero, as for a one-bank :PROG.
 *
 * Returns 0; 1 when the file's header asks for a Bank 2 that the file does not hold (the page
 * tables are set as for a 1-bank file; SINTRAN III starts such a program as a 1-bank program
 * with warning 310B, prog_load_bank2 in load_prog.c); -1 when the 64K words at phys_base are not
 * all memory or Bank 2 could not be read.
 */
int machine_prog_map_two_bank(const char *image_file, uint32_t phys_base, bool verbose)
{
    const uint32_t pit_normal = 1;    /* UPITN */
    const uint32_t pit_alternate = 2; /* UPITA */
    const uint32_t pages = 64;        /* 64 pages of 1K words = one bank of 64K words */
    /* WPM, RPM, FPM (bits 31, 30, 29) set, ring bits 26:25 = 0: a ring 0 page that may be
     * read, written and run (ND-100 FD 3.3.3, page table entry). */
    const uint32_t pte_rwf = (UINT32_C(1) << 31) | (UINT32_C(1) << 30) | (UINT32_C(1) << 29);

    if ((phys_base & 0x3FFu) != 0 || mms_memory_bank_lookup(phys_base) == NULL ||
        mms_memory_bank_lookup(phys_base + 0xFFFFu) == NULL)
    {
        LOG(LOG_CAT_MACHINE, LOG_ERROR, "2-bank :PROG: no 64K words of memory at %o\n",
            (unsigned)phys_base);
        return -1;
    }
    /* The 64K words behind page table 2 of a 2-bank file are not cleared: Bank 2 is loaded over
     * what the 2-bank programs before it left there. Lane 2 (SINTRAN III VSX/500 L on nd100x,
     * nd-lang probes FL2, RD2, PP2, docs/measurements/test-system-layout-2026-12-13.md lane C
     * round 4): RD2 read FL2's fill in every page 1-77B, PP2 the words of its own pages outside
     * its Bank 2. A new terminal memory is zero (nd100_run_load_empty clears the whole memory).
     * A 1-bank file: see below. Lane C's probes DMP33, PZ33, FL3 and RD3 read and wrote Bank 1
     * after MON 33B because MON 33B leaves status bit 0 at 0 (BUGS.md L1, closed), not because
     * page table 2 maps Bank 1. */
    int result = 0;
    bool bank2_loaded = false; /* a Bank 2 was loaded: page table 2 maps the 2-bank area */
    if (image_file != NULL)
    {
        const int bank2 = prog_load_bank2(image_file, phys_base, verbose);
        bank2_loaded = bank2 > 0;
        if (bank2 == PROG_BANK2_NOT_ON_FILE)
        {
            /* The header asks for a Bank 2 the file does not hold: SINTRAN III starts the
             * program as a 1-bank program with warning 310B (load_prog.c). The 64K words behind
             * page table 2 stay zero, as for a 1-bank file. */
            result = 1;
        }
        else if (bank2 < 0)
        {
            LOG(LOG_CAT_MACHINE, LOG_ERROR, "Error loading Bank 2 of '%s'\n", image_file);
            return -1;
        }
    }

    /* A 1-bank file (or a :BPUN): the 64K words behind page table 2 are left as they were. Lane 2
     * (round 4, probes FL2, RD3, RD2): a 1-bank program between two 2-bank programs did not change
     * what the first left there. They are zero after a log-in (nd100_run_load_empty), as PED-ENG-J
     * saw them (section 14 of nd-lang docs/measurements/nd100-compilers-shell-2026-11-30.md: the
     * first program after the log-in there). Whether a 1-bank program's page table 2 maps the same
     * physical pages as a 2-bank program's Bank 2 on lane 2 is not measured. */

    /* Extended addressing (SEX) before the entries are written: SINTRAN III L runs with it (SEX 150406B in
     * the resident at 030501B, 033100B and 042656B, no REX there; NDInsight
     * tools/sintran-segment-carver/versions/L-VSX-500/resident/SINTRAN-DATA_commoncode.dis). An entry is
     * then two words with a 14-bit physical page; in the 16-bit form of normal addressing only pages
     * 0-777B fit, and a reentrant segment the run puts at page 1000B or above (MON 323B,
     * ndmon_segment_in_memory) was read from page 0 (test_ndmon_shell test_segment_above_page_777). */
    cpu_setbit_sts_msb(STS_EXTENDED_ADDRESSING, 1);
    for (uint32_t vpn = 0; vpn < pages; vpn++)
    {
        mms_update_page_table_entry(pit_normal, vpn, Four, pte_rwf | vpn);
        mms_update_page_table_entry(pit_alternate, vpn, Four, pte_rwf | ((phys_base >> 10) + vpn));
    }

    /* PCR: PT = 1 (bits 10:9), ring 0 (bits 1:0); APT (bits 8:7) = 2 for a 2-bank file, = 1 (the
     * normal table) for a 1-bank file or a :BPUN until MON 33B. Measured on lane 2 with the debugger
     * at the first instruction (nd-lang docs/measurements/lane-c-round5-2026-12-14.md): the 2-bank
     * PTMT had PCR 004404B (PT 1, APT 2), the 1-bank TAILT and PED-ENG-J and the :BPUN COS-FAU-VSX-E03
     * and XMSG-XROUT-L03 had 004204B (PT 1, APT 1), all with status bit 0 as set below. */
    machine_prog_set_start_map(bank2_loaded);
    cpu_setbit_sts_msb(STS_PAGING_ON, 1);
    return result;
}

/* The page-table setting (PCR) and status bit 0 (PTM) a background program starts with, the
 * page tables themselves unchanged: page table 1, alternative page table 2 and PTM 1 for a 2-bank
 * :PROG whose Bank 2 was loaded; else page table 1 for both fields and PTM 0; ring 0. Also the
 * start of every LOAD-BINARY (nd100_run_start_at: SINTRAN's BACTP 004214). */
void machine_prog_set_start_map(bool bank2)
{
    const uint32_t pit_normal = 1;    /* UPITN */
    const uint32_t pit_alternate = 2; /* UPITA */
    g_reg->reg_PCR[CURR_LEVEL] =
        (uint16_t)((pit_normal << 9) | ((bank2 ? pit_alternate : pit_normal) << 7));
    if (bank2)
    {
        g_reg->reg[gPIL][_STS] |= 1u; /* PTM = 1: a 2-bank :PROG starts on Bank 2 for data (lane 2, PTMT) */
    }
    else
    {
        g_reg->reg[gPIL][_STS] &= (uint16_t)~1u; /* PTM = 0 (lane 2: TAILT, PED-ENG-J, the :BPUN files); MON 33B does not set it */
    }
}

int machine_rt_map_segment(const uint16_t *words, unsigned low, unsigned high, unsigned ring)
{
    const uint32_t pit = 1; /* NPIT = APIT = 1B (nd-lang docs/measurements/rt-start-lane2-2026-12-06.md) */
    if (words == NULL || low > high || high > 0xFFFFu || ring > 3u)
    {
        return -1;
    }
    /* WPM, RPM, FPM (bits 31, 30, 29), ring in bits 26:25 (ND-100 FD 3.3.3, page table entry) */
    const uint32_t pte_rwf = (UINT32_C(1) << 31) | (UINT32_C(1) << 30) | (UINT32_C(1) << 29) |
                             ((uint32_t)ring << 25);
    const uint32_t first = low >> 10;
    const uint32_t last = high >> 10;
    cpu_setbit_sts_msb(STS_EXTENDED_ADDRESSING, 1); /* as machine_prog_map_two_bank: SINTRAN III L runs with SEX */
    for (uint32_t vpn = 0; vpn < 64u; vpn++)
    {
        mms_update_page_table_entry(pit, vpn, Four, (vpn >= first && vpn <= last) ? (pte_rwf | vpn) : 0u);
    }
    for (uint32_t a = first << 10; a <= ((last << 10) | 0x3FFu); a++)
    {
        mms_write_physical_memory((int)a, words[a], false);
    }
    /* PCR: PT = 1 (bits 10:9), APT = 1 (bits 8:7), ring (bits 1:0) */
    g_reg->reg_PCR[CURR_LEVEL] = (uint16_t)((pit << 9) | (pit << 7) | ring);
    cpu_setbit_sts_msb(STS_PAGING_ON, 1);
    return 0;
}

/* An RT program with two segments (nd100_run_load_rt with Nd100RtImage.words2). Lane 2, DSDS (nd-lang
 * docs/measurements/test-content-lane2-2026-12-17.md sections 4 and 8): segment one DSDSSEG has PIT 2 and RF,
 * segment two DSDDSEG PIT 1 and RFW, and the description NPIT 2B APIT 1B. Each segment's pages go into its own page
 * table: segment one in NPIT at physical = virtual, segment two in APIT in the second 64K words
 * (the caller passes ND100_RUN_BANK2_PHYS_BASE), each page only where the segment has words, as machine_rt_map_segment does for one.
 * PCR: PT = NPIT, APT = APIT, the ring. STS PTM = 0: lane 2's probe PTA (nd-lang
 * docs/measurements/test-content-lane2-2026-12-17.md section 11) read segment one through B at its start, and
 * segment two only after BSET ONE SSPTM. */
int machine_rt_map_two_segments(const uint16_t *words, unsigned low, unsigned high, bool fetch_only1,
                                const uint16_t *words2, unsigned low2, unsigned high2, unsigned npit, unsigned apit,
                                unsigned ring, uint32_t phys_base2)
{
    const unsigned np = npit, ap = apit;
    if (words == NULL || words2 == NULL || low > high || high > 0xFFFFu || ring > 3u || (np != 1u && np != 2u) ||
        (ap != 1u && ap != 2u) || np == ap || low2 > high2 || high2 > 0xFFFFu || (phys_base2 & 0x3FFu) != 0 ||
        mms_memory_bank_lookup(phys_base2) == NULL || mms_memory_bank_lookup(phys_base2 + 0xFFFFu) == NULL)
    {
        return -1;
    }
    const uint32_t rpm_fpm = (UINT32_C(1) << 30) | (UINT32_C(1) << 29) | ((uint32_t)ring << 25);
    const uint32_t wpm = UINT32_C(1) << 31;
    const uint32_t pte1 = rpm_fpm | (fetch_only1 ? 0u : wpm);
    const uint32_t pte2 = rpm_fpm | wpm;
    const uint32_t f1 = low >> 10, l1 = high >> 10;
    const uint32_t f2 = low2 >> 10, l2 = high2 >> 10;
    const uint32_t base2 = phys_base2 >> 10;
    cpu_setbit_sts_msb(STS_EXTENDED_ADDRESSING, 1); /* as machine_prog_map_two_bank: SINTRAN III L runs with SEX */
    for (uint32_t vpn = 0; vpn < 64u; vpn++)
    {
        mms_update_page_table_entry(np, vpn, Four, (vpn >= f1 && vpn <= l1) ? (pte1 | vpn) : 0u);
        mms_update_page_table_entry(ap, vpn, Four, (vpn >= f2 && vpn <= l2) ? (pte2 | (base2 + vpn)) : 0u);
    }
    for (uint32_t a = f1 << 10; a <= ((l1 << 10) | 0x3FFu); a++)
    {
        mms_write_physical_memory((int)a, words[a], false);
    }
    for (uint32_t a = f2 << 10; a <= ((l2 << 10) | 0x3FFu); a++)
    {
        mms_write_physical_memory((int)(phys_base2 + a), words2[a], false);
    }
    g_reg->reg_PCR[CURR_LEVEL] = (uint16_t)((np << 9) | (ap << 7) | ring);
    g_reg->reg[gPIL][_STS] &= (uint16_t)~1u; /* PTM = 0 at the start (lane 2, probe PTA: see above) */
    cpu_setbit_sts_msb(STS_PAGING_ON, 1);
    return 0;
}

int machine_program_load(BOOT_TYPE boot_type, int boot_unit, const char *image_file, bool verbose,
                         uint16_t text_start, bool overlay_deposit)
{
    int boot_address;
    g_start_addr = 0;

    switch (boot_type)
    {
    case BOOT_BP:
        boot_address = bpun_bp_load(image_file);
        if (boot_address < 0)
        {
            LOG(LOG_CAT_MACHINE, LOG_ERROR, "Error loading BP file '%s'\n", image_file);
            return PROGRAM_LOAD_ERR_LOAD;
        }
        break;

    case BOOT_BPUN:
        boot_address = bpun_load(image_file, verbose);
        if (boot_address < 0)
        {
            LOG(LOG_CAT_MACHINE, LOG_ERROR, "Error loading BPUN file '%s'\n", image_file);
            return PROGRAM_LOAD_ERR_LOAD;
        }
        g_start_addr = boot_address;
        break;
    case BOOT_AOUT:
#ifdef _WIN32
        /* load_aout is not built on Windows, so these two are not read here (MinGW -Werror=unused-parameter). */
        (void)text_start;
        (void)overlay_deposit;
        LOG(LOG_CAT_MACHINE, LOG_ERROR,
            "Error: AOUT boot not available on Windows (libsymbols not ported yet)\n");
        return PROGRAM_LOAD_ERR_LOAD;
#else
        boot_address = load_aout(image_file, verbose, write_memory, text_start, overlay_deposit);
        if (boot_address < 0)
        {
            LOG(LOG_CAT_MACHINE, LOG_ERROR, "Error loading AOUT file '%s'\n", image_file);
            return PROGRAM_LOAD_ERR_LOAD;
        }
        g_start_addr = boot_address;
#endif
        break;
    case BOOT_PROG:
        /* SINTRAN :PROG loadable image. LoadPROG() writes the Bank 1 image to
         * physical memory and returns the program start address. Unlike BPUN,
         * the entry is the real start address (no separate boot/action fields). */
        boot_address = prog_load(image_file, verbose);
        if (boot_address < 0)
        {
            LOG(LOG_CAT_MACHINE, LOG_ERROR, "Error loading PROG file '%s'\n", image_file);
            return PROGRAM_LOAD_ERR_LOAD;
        }
        g_start_addr = boot_address;
        break;
    case BOOT_FLOPPY:
        // Record mount state for UI/menus; device still boots via BPUN for now
        machine_mount_floppy(image_file, 0);

        boot_address = bpun_load(image_file, verbose);
        if (boot_address < 0)
        {
            LOG(LOG_CAT_MACHINE, LOG_ERROR, "Error loading BPUN file\n");
            return PROGRAM_LOAD_ERR_LOAD;
        }

        g_start_addr = boot_address;
        break;
    case BOOT_SMD:

        // Only mount from MEMFS file if not already mounted (gateway/OPFS mounts take priority)
        if (!machine_is_mounted(DRIVE_SMD, boot_unit))
        {
            machine_mount_smd(image_file, boot_unit);
        }

        boot_address = devmgr_boot_from(DEVICE_TYPE_DISC_SMD, boot_unit);
        if (boot_address < 0)
        {
            LOG(LOG_CAT_MACHINE, LOG_ERROR, "Error booting from SMD unit %d\n", boot_unit);
            return PROGRAM_LOAD_ERR_BOOT;
        }
        g_start_addr = boot_address;
        break;
    case BOOT_WINCHESTER:

        // Only mount from MEMFS file if not already mounted
        if (!machine_is_mounted(DRIVE_WINCHESTER, boot_unit))
        {
            machine_mount_winchester(image_file, boot_unit);
        }

        boot_address = devmgr_boot_from(DEVICE_TYPE_DISC_WINCHESTER, boot_unit);
        if (boot_address < 0)
        {
            LOG(LOG_CAT_MACHINE, LOG_ERROR, "Error booting from Winchester unit %d\n", boot_unit);
            return PROGRAM_LOAD_ERR_BOOT;
        }
        g_start_addr = boot_address;
        break;
    case BOOT_SCSI:

        // Only mount from MEMFS file if not already mounted
        if (!machine_is_mounted(DRIVE_SCSI, boot_unit))
        {
            machine_mount_scsi(image_file, boot_unit);
        }

        boot_address = devmgr_boot_from(DEVICE_TYPE_DISC_SCSI, boot_unit);
        if (boot_address < 0)
        {
            LOG(LOG_CAT_MACHINE, LOG_ERROR, "Error booting from SCSI unit %d\n", boot_unit);
            return PROGRAM_LOAD_ERR_BOOT;
        }
        g_start_addr = boot_address;
        break;
    case BOOT_TAPE:
        boot_address = tape_leader_load(image_file, verbose);
        if (boot_address < 0)
        {
            LOG(LOG_CAT_MACHINE, LOG_ERROR, "Error booting tape '%s'\n", image_file);
            return PROGRAM_LOAD_ERR_BOOT;
        }
        g_start_addr = boot_address;
        break;

    case BOOT_CDC:

        /* The NORD TSS cartridge disc. On real hardware the LOAD button and
         * microcode read sector 0 into core and start at 0; TSS's own
         * LOAD-SYSTEM command (LOADV) does exactly the same thing at runtime.
         * The CDC controller keeps its surface in memory, so there is no
         * mount step here - the image is attached with --cdc=FILE. */
        boot_address = devmgr_boot_from(DEVICE_TYPE_CDC, boot_unit);
        if (boot_address < 0)
        {
            LOG(LOG_CAT_MACHINE, LOG_ERROR, "Error booting from CDC disc\n");
            return PROGRAM_LOAD_ERR_BOOT;
        }
        g_start_addr = boot_address;
        break;
    case BOOT_NONE:
        return -1;
    default:
        break;
    }

    machine_auto_mount_drives();
    return 0;
}

/** DEVICE MOUNTING */

// Return true if the drive is already mounted
bool machine_is_mounted(DRIVE_TYPE drive_type, int unit)
{
    MountedDriveInfo_t *drives = NULL;
    int max_units = 0;

    // Determine which array to use and max units
    drives = drives_for_type(drive_type, &max_units);
    if (!max_units)
    {
        return false;
    }

    // Check if unit is valid
    if (unit < 0 || unit >= max_units)
    {
        return false;
    }

    // Safety check for NULL array
    if (!drives)
    {
        return false;
    }

    return drives[unit].is_mounted;
}

// Mount a drive to the specified unit
/* Open a local disk image for mount_drive(): read-write, or read-only (and
 * marked write-protected) when the file may not be written. Fills the
 * drive's file handle and size. Returns false if the file cannot be opened. */
static bool open_local_image(MountedDriveInfo_t *drive, const char *image_path)
{
    drive->is_writeprotected = false;

    // Local file - open for read-write binary
    FILE *file = fopen(image_path, "rb+");
    if (!file)
    {
        int saved_errno = errno;
        // If we dont have write access, try to open the file for read-only
        if (saved_errno == EACCES || saved_errno == EROFS || saved_errno == EPERM)
        {
            file = fopen(image_path, "rb"); // fallback
            if (file)
            {
                drive->is_writeprotected = true;
            }
        }
        if (!file)
        {
            return false;
        }
    }
    if (file)
    {
        // Get file size
        fseek(file, 0, SEEK_END);
        long file_size = ftell(file);
        fseek(file, 0, SEEK_SET);

        drive->is_remote = false;
        drive->data.local_file = file;
        drive->data_size = (size_t)file_size;
    }
    else
    {
        LOG(LOG_CAT_MACHINE, LOG_ERROR, "mount_drive: Failed to open %s\n", image_path);
        drive->is_mounted = false;
        return false;
    }
    return true;
}

void machine_mount_drive(DRIVE_TYPE drive_type, int unit, const char *md5, const char *name,
                         const char *description, const char *image_path)
{
    MountedDriveInfo_t *drives = NULL;
    int max_units = 0;

    // Determine which array to use and max units
    drives = drives_for_type(drive_type, &max_units);
    if (!max_units)
    {
        return; // Unknown drive type
    }

    // Check if unit is valid
    if (unit < 0 || unit >= max_units)
    {
        return;
    }

    // Lazy init if drive arrays not yet allocated
    if (!drives)
    {
        (void)machine_init_drive_arrays(); /* checked through drives below */
        drives = drives_for_type(drive_type, NULL);
        if (!drives)
        {
            return;
        }
    }

    // Handle image path (HTTP download or local file)
    if (image_path)
    {
        // Set block size based on drive type
        if (drive_type == DRIVE_SMD)
        {
            drives[unit].block_size = 1024; // 1KB for SMD
        }
        else if (drive_type == DRIVE_SCSI)
        {
            drives[unit].block_size = 1024; // 1KB for the ND SCSI disk (Micropolis 1375-ND)
        }
        else
        {
            // For floppy, we'll use 512 bytes as default, but could be determined from file
            drives[unit].block_size = 512; // 512 bytes for floppy
        }

        // Store the image path
        snprintf(drives[unit].image_path, sizeof(drives[unit].image_path), "%s", image_path);

        // Check if it's an HTTP URL (case insensitive)
        if (strncasecmp(image_path, "http", 4) == 0)
        {
            char *image_data = dl_download_file(image_path);
            size_t image_size = dl_get_downloaded_size(); // Use actual size instead of strlen()
            if (image_data && image_size > 3 && strcmp(image_path + strlen(image_path) - 3, ".gz") == 0)
            {
                // The software archive stores every image as <name>.img.gz
                size_t raw_size = 0;
                unsigned char *raw = nd_gunzip((const unsigned char *)image_data, image_size, &raw_size);
                free(image_data);
                image_data = (char *)raw;
                image_size = raw_size;
                if (!image_data)
                {
                    LOG(LOG_CAT_MACHINE, LOG_ERROR, "Error: %s is not a valid gzip file\n",
                        image_path);
                }
            }
            if (image_data)
            {
                drives[unit].is_remote = true;
                drives[unit].data.remote_data = image_data;
                drives[unit].data_size = image_size;
            }
            else
            {
                return;
            }
        }
        else
        {
            if (!open_local_image(&drives[unit], image_path))
            {
                return;
            }
        }
    }

    // Mount the drive
    drives[unit].is_mounted = true;

    snprintf(drives[unit].md5, sizeof(drives[unit].md5), "%s", md5);

    snprintf(drives[unit].name, sizeof(drives[unit].name), "%s", name);

    snprintf(drives[unit].description, sizeof(drives[unit].description), "%s", description);
}

// Unmount a drive from the specified unit
void machine_unmount_drive(DRIVE_TYPE drive_type, int unit)
{
    MountedDriveInfo_t *drives = NULL;
    int max_units = 0;

    // Determine which array to use and max units
    drives = drives_for_type(drive_type, &max_units);
    if (!max_units)
    {
        LOG(LOG_CAT_MACHINE, LOG_ERROR, "Error: Invalid drive type\n");
        return;
    }

    // Check if unit is valid
    if (unit < 0 || unit >= max_units)
    {
        LOG(LOG_CAT_MACHINE, LOG_ERROR, "Error: Invalid unit %d for drive type %d\n", unit,
            drive_type);
        return;
    }

    // Check if array is initialized
    if (!drives)
    {
        LOG(LOG_CAT_MACHINE, LOG_ERROR, "Error: Drive arrays not initialized\n");
        return;
    }

    // Check if drive is mounted
    if (drives[unit].name[0] == '\0')
    {
        LOG(LOG_CAT_MACHINE, LOG_ERROR, "Error: No drive mounted on %s unit %d\n",
            drive_type_name(drive_type), unit);
        return;
    }

    // Unmount the drive
    LOG(LOG_CAT_MACHINE, LOG_INFO, "Unmounting %s from %s unit %d:\n", drives[unit].name,
        drive_type_name(drive_type), unit);

    // Clean up data based on type
    if (drives[unit].is_opfs || drives[unit].is_gateway)
    {
        // OPFS/gateway drives have no FILE* or malloc'd data - nothing to free
        drives[unit].data.local_file = NULL;
    }
    else if (drives[unit].is_remote)
    {
        // Free downloaded remote data
        if (drives[unit].data.remote_data)
        {
            free(drives[unit].data.remote_data);
            drives[unit].data.remote_data = NULL;
        }
    }
    else
    {
        // Close local file
        if (drives[unit].data.local_file)
        {
            /* The image is open rb+, so a failed close can lose a buffered
             * sector write. Nothing can be retried at this point, but it
             * must not pass unnoticed. */
            bool lost = (ferror(drives[unit].data.local_file) != 0);
            if (fclose(drives[unit].data.local_file) != 0)
            {
                lost = true;
            }
            drives[unit].data.local_file = NULL;
            if (lost)
            {
                LOG(LOG_CAT_MACHINE, LOG_ERROR,
                    "unit %d: the image may not have been written back completely", unit);
            }
        }
    }

    // Clear the drive entry
    drives[unit].is_mounted = false;
    drives[unit].is_opfs = false;
    drives[unit].is_gateway = false;
    drives[unit].md5[0] = '\0';
    drives[unit].name[0] = '\0';
    drives[unit].description[0] = '\0';
    drives[unit].image_path[0] = '\0';
    drives[unit].is_remote = false;
    drives[unit].data_size = 0;
    drives[unit].block_size = 0;
}

// List mounted drives for the specified drive type
MountedDriveInfo_t *machine_list_mount(DRIVE_TYPE drive_type)
{
    return drives_for_type(drive_type, NULL);
}

#ifdef __EMSCRIPTEN__
/* OPFS block I/O via JavaScript.
 * In Worker mode, JS calls SyncAccessHandle.read/write directly.
 * In Direct mode, JS reads/writes an in-memory ArrayBuffer.
 * These EM_JS functions call into the global opfsBlockRead/Write
 * which are set up by emu-worker.js or emu-proxy.js.
 */
/* driveType is threaded through so OPFS storage is namespaced per type - SCSI
 * unit 0 must not alias SMD unit 0 in the SyncAccessHandle pool. Matches the
 * gateway_block_*_js signature. */
EM_JS(int, opfs_block_read_js, (int driveType, int unit, uint8_t *buffer, int bytes, int offset), {
    if (typeof opfsBlockRead === 'function')
    {
        return opfsBlockRead(driveType, unit, buffer, bytes, offset);
    }
    return -1;
});

EM_JS(int, opfs_block_write_js,
      (int driveType, int unit, const uint8_t *buffer, int bytes, int offset), {
          if (typeof opfsBlockWrite === 'function')
          {
              return opfsBlockWrite(driveType, unit, buffer, bytes, offset);
          }
          return -1;
      });

EM_JS(int, opfs_is_available_js, (int driveType, int unit), {
    if (typeof opfsIsAvailable === 'function')
    {
        return opfsIsAvailable(driveType, unit);
    }
    return 0;
});

/* Gateway block I/O via JavaScript sub-worker.
 * In Worker mode, a dedicated sub-worker holds a WebSocket to the gateway
 * server and uses SharedArrayBuffer + Atomics for synchronous block I/O.
 * These EM_JS functions call into the global gatewayBlockRead/Write
 * which are set up by emu-worker.js.
 */
EM_JS(int, gateway_block_read_js, (int driveType, int unit, uint8_t *buffer, int bytes, int offset),
      {
          if (typeof gatewayBlockRead === 'function')
          {
              return gatewayBlockRead(driveType, unit, buffer, bytes, offset);
          }
          return -1;
      });

EM_JS(int, gateway_block_write_js,
      (int driveType, int unit, const uint8_t *buffer, int bytes, int offset), {
          if (typeof gatewayBlockWrite === 'function')
          {
              return gatewayBlockWrite(driveType, unit, buffer, bytes, offset);
          }
          return -1;
      });

EM_JS(int, gateway_is_available_js, (int driveType, int unit), {
    if (typeof gatewayIsAvailable === 'function')
    {
        return gatewayIsAvailable(driveType, unit);
    }
    return 0;
});
#endif

/* Mount an SMD drive for OPFS mode (no FILE* needed).
 * The actual I/O goes through JS opfsBlockRead/Write. */
void machine_mount_drive_opfs(DRIVE_TYPE drive_type, int unit, const char *name,
                              const char *description, size_t image_size)
{
    MountedDriveInfo_t *drives = NULL;
    int max_units = 0;

    drives = drives_for_type(drive_type, &max_units);
    if (!max_units)
    {
        return; // Unknown drive type
    }

    if (unit < 0 || unit >= max_units)
    {
        return;
    }

    if (!drives)
    {
        (void)machine_init_drive_arrays(); /* checked through drives below */
        drives = drives_for_type(drive_type, NULL);
        if (!drives)
        {
            return;
        }
    }

    drives[unit].is_mounted = true;
    drives[unit].is_remote = false;
    drives[unit].is_opfs = true;
    drives[unit].is_writeprotected = false;
    drives[unit].data.local_file = NULL;
    drives[unit].data_size = image_size;
    drives[unit].block_size = (drive_type == DRIVE_FLOPPY) ? 512 : 1024;

    snprintf(drives[unit].md5, sizeof(drives[unit].md5), "%s", "opfs");
    snprintf(drives[unit].name, sizeof(drives[unit].name), "%s", name);
    snprintf(drives[unit].description, sizeof(drives[unit].description), "%s", description);
    drives[unit].image_path[0] = '\0';
}

/* Mount a drive for gateway mode (block I/O via WebSocket, no FILE*).
 * The actual I/O goes through JS gatewayBlockRead/Write. */
void machine_mount_drive_gateway(DRIVE_TYPE drive_type, int unit, const char *name,
                                 const char *description, size_t image_size)
{
    MountedDriveInfo_t *drives = NULL;
    int max_units = 0;

    drives = drives_for_type(drive_type, &max_units);
    if (!max_units)
    {
        return; // Unknown drive type
    }

    if (unit < 0 || unit >= max_units)
    {
        return;
    }

    if (!drives)
    {
        (void)machine_init_drive_arrays(); /* checked through drives below */
        drives = drives_for_type(drive_type, NULL);
        if (!drives)
        {
            return;
        }
    }

    drives[unit].is_mounted = true;
    drives[unit].is_remote = false;
    drives[unit].is_opfs = false;
    drives[unit].is_gateway = true;
    drives[unit].is_writeprotected = false;
    drives[unit].data.local_file = NULL;
    drives[unit].data_size = image_size;
    drives[unit].block_size = (drive_type == DRIVE_FLOPPY) ? 512 : 1024;

    snprintf(drives[unit].md5, sizeof(drives[unit].md5), "%s", "gateway");
    snprintf(drives[unit].name, sizeof(drives[unit].name), "%s", name);
    snprintf(drives[unit].description, sizeof(drives[unit].description), "%s", description);
    drives[unit].image_path[0] = '\0';
}

// Callback-based block READ for block devices
/* Copy bytes at offset from a mounted remote (downloaded) or local image
 * into buffer, zero-filling past the end of the data. Returns 1 on success,
 * 0 if a remote image ends before offset, -1 on error. */
static int read_entry_bytes(MountedDriveInfo_t *entry, uint8_t *buffer, size_t bytes, size_t offset)
{
    if (entry->is_remote)
    {
        if (!entry->data.remote_data)
        {
            return -1;
        }
        if (offset >= entry->data_size)
        {
            return 0;
        }
        size_t to_copy = bytes;
        if (offset + to_copy > entry->data_size)
        {
            to_copy = entry->data_size - offset;
        }
        memcpy(buffer, entry->data.remote_data + offset, to_copy);
        if (to_copy < bytes)
        {
            memset(buffer + to_copy, 0, bytes - to_copy);
        }
    }
    else
    {
        if (!entry->data.local_file)
        {
            return -1;
        }
        if (fseek(entry->data.local_file, (long)offset, SEEK_SET) != 0)
        {
            return -1;
        }
        size_t read_bytes = fread(buffer, 1, bytes, entry->data.local_file);
        if (read_bytes < bytes)
        {
            memset(buffer + read_bytes, 0, bytes - read_bytes);
        }
    }
    return 1;
}

/* Diagnostic for machine_block_read(): logs the first five floppy block
 * reads (drive state, address, block size). */
static void log_floppy_read_diag(const MountedDriveInfo_t *drives, int unit, uint32_t block_address,
                                 size_t block_size)
{
    static int floppy_read_log = 0;
    if (floppy_read_log < 5)
    {
        floppy_read_log++;
        log_write(LOG_CAT_FLOPPY, LOG_DEBUG,
                  "[FLOPPY-DIAG] machine_block_read: unit=%d drives=%s mounted=%d gateway=%d "
                  "opfs=%d remote=%d size=%d blkAddr=%u blkSize=%u\n",
                  unit, drives ? "ok" : "NULL", drives ? drives[unit].is_mounted : -1,
                  drives ? drives[unit].is_gateway : -1, drives ? drives[unit].is_opfs : -1,
                  drives ? drives[unit].is_remote : -1, drives ? (int)drives[unit].data_size : -1,
                  block_address, (unsigned)block_size);
    }
}

int machine_block_read(Device *device, uint8_t *buffer, size_t size, uint32_t block_address,
                       int unit)
{
    if (!device || !buffer || size == 0)
    {
        return -1;
    }

    DRIVE_TYPE drive_type;
    int max_units = 0;
    if (!drive_type_for_device(device, &drive_type))
    {
        return -1;
    }
    MountedDriveInfo_t *drives = drives_for_type(drive_type, &max_units);
    // drives[unit] is indexed below - bound it. SCSI has 7 units where SMD has 4
    // and floppy 3, so an unchecked unit would index past the shorter arrays.
    if (unit < 0 || unit >= max_units)
    {
        return -1;
    }

    if (Log_IsEnabled(LOG_CAT_FLOPPY, LOG_DEBUG) && drive_type == DRIVE_FLOPPY)
    {
        log_floppy_read_diag(drives, unit, block_address, device->blockSizeBytes);
    }

    if (!drives)
    {
        return -1;
    }

    // block size is determined by the device; size is number of blocks
    size_t bytes = size * device->blockSizeBytes;
    size_t offset = (size_t)block_address * device->blockSizeBytes;

    MountedDriveInfo_t *entry = &drives[unit];
    if (!entry->is_mounted)
    {
        return -1; // not mounted
    }

#ifdef __EMSCRIPTEN__
    if (entry->is_opfs && opfs_is_available_js((int)drive_type, unit))
    {
        int rc = opfs_block_read_js((int)drive_type, unit, buffer, (int)bytes, (int)offset);
        if (rc < 0)
        {
            return -1;
        }
        if ((size_t)rc < bytes)
        {
            memset(buffer + rc, 0, bytes - rc);
        }
        return (int)size;
    }

    if (entry->is_gateway && gateway_is_available_js((int)drive_type, unit))
    {
        int rc = gateway_block_read_js((int)drive_type, unit, buffer, (int)bytes, (int)offset);
        if (rc < 0)
        {
            return -1;
        }
        if ((size_t)rc < bytes)
        {
            memset(buffer + rc, 0, bytes - rc);
        }
        return (int)size;
    }
#endif

    int rc = read_entry_bytes(entry, buffer, bytes, offset);
    if (rc <= 0)
    {
        return rc;
    }
    return (int)size; // number of blocks
}

// Callback-based block WRITE for block devices
int machine_block_write(Device *device, const uint8_t *buffer, size_t size, uint32_t block_address,
                        int unit)
{
    if (!device || !buffer || size == 0)
    {
        return -1;
    }

    DRIVE_TYPE drive_type;
    int max_units = 0;
    if (!drive_type_for_device(device, &drive_type))
    {
        return -1;
    }
    MountedDriveInfo_t *drives = drives_for_type(drive_type, &max_units);
    // drives[unit] is indexed below - bound it. SCSI has 7 units where SMD has 4
    // and floppy 3, so an unchecked unit would index past the shorter arrays.
    if (unit < 0 || unit >= max_units)
    {
        return -1;
    }
    if (!drives)
    {
        return -1;
    }

    // block size is determined by the device; size is number of blocks
    size_t bytes = size * device->blockSizeBytes;
    size_t offset = (size_t)block_address * device->blockSizeBytes;

    MountedDriveInfo_t *entry = &drives[unit];
    if (!entry->is_mounted)
    {
        return -1; // not mounted
    }

#ifdef __EMSCRIPTEN__
    if (entry->is_opfs && opfs_is_available_js((int)drive_type, unit))
    {
        int rc = opfs_block_write_js((int)drive_type, unit, buffer, (int)bytes, (int)offset);
        return (rc >= 0) ? (int)size : -1;
    }

    if (entry->is_gateway && gateway_is_available_js((int)drive_type, unit))
    {
        int rc = gateway_block_write_js((int)drive_type, unit, buffer, (int)bytes, (int)offset);
        return (rc >= 0) ? (int)size : -1;
    }
#endif

    if (entry->is_remote)
    {
        // For remote images in-memory, allow write if buffer exists and fits
        if (!entry->data.remote_data)
        {
            return -1;
        }
        if (offset + bytes > entry->data_size)
        {
            return -1; // out of bounds
        }
        memcpy(entry->data.remote_data + offset, buffer, bytes);
    }
    else
    {
        if (!entry->data.local_file)
        {
            return -1;
        }
        if (fseek(entry->data.local_file, (long)offset, SEEK_SET) != 0)
        {
            return -1;
        }
        /* A short write loses part of a sector. Report it the same way a
         * failed seek is reported, so the controller can raise an error
         * instead of the guest believing the write succeeded. */
        if (fwrite(buffer, 1, bytes, entry->data.local_file) != bytes)
        {
            LOG(LOG_CAT_MACHINE, LOG_ERROR, "short write to the image at offset %zu", offset);
            return -1;
        }
        if (fflush(entry->data.local_file) != 0)
        {
            LOG(LOG_CAT_MACHINE, LOG_ERROR, "could not flush the image at offset %zu", offset);
            return -1;
        }
    }
    return (int)size;
}

// Callback-based DISK INFO for block devices
// Needed to retrive info about image size and if its write protected
int machine_block_disk_info(Device *device, size_t *image_size, bool *is_write_protected, int unit)
{
    if (!device)
    {
        return -1;
    }

    // Set
    *image_size = 0;
    *is_write_protected = true;

    DRIVE_TYPE drive_type;
    int max_units = 0;
    if (!drive_type_for_device(device, &drive_type))
    {
        return -1;
    }
    MountedDriveInfo_t *drives = drives_for_type(drive_type, &max_units);
    // drives[unit] is indexed below - bound it. SCSI has 7 units where SMD has 4
    // and floppy 3, so an unchecked unit would index past the shorter arrays.
    if (unit < 0 || unit >= max_units)
    {
        return -1;
    }
    if (!drives)
    {
        return -1;
    }

    MountedDriveInfo_t *entry = &drives[unit];
    if (!entry->is_mounted)
    {
        return -1; // not mounted
    }

    *image_size = entry->data_size;

    // OPFS, gateway, and remote files are always NOT write protected
    // Local files are write protected if we dont have access to write to the file
    if (entry->is_opfs || entry->is_gateway || entry->is_remote)
    {
        *is_write_protected = false;
    }
    else
    {
        *is_write_protected = entry->is_writeprotected;
    }

    return 0;
}
