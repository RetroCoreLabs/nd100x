/*
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * machine_config.c - controller registry, INI parser, and validator for the
 * machine configuration model. See machine_config.h and
 * docs/MACHINE-CONFIG-DESIGN.md.
 *
 * The INI parser is a small hand-written tokenizer (no external INI dependency).
 * Every rejection is reported with the file name, the 1-based line number, and a
 * short "what/why/how to fix" message.
 */

#include "machine_config.h"
#include "nd_printf.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdarg.h>
#include <errno.h>

#include "../cpu/cpu_types.h" /* CpuType (ND100, ND110, ...) */
#include "../cpu/cpu_model.h" /* CpuModel_FromName / _Name    */
#include "../devices/hdlc/hdlc_link_spec.h" /* serial mode: baud list, availability */


/* ------------------------------------------------------------------ */
/* Controller registry                                                 */
/* ------------------------------------------------------------------ */
/* IOX base per thumbwheel. Index is the thumbwheel number. Wheels outside a
 * controller's [min_wheel,max_wheel] are 0 and never referenced. */
// clang-format off
static const uint16_t iox_smd[]    = { 001540 };                               /* wheel 0 */
static const uint16_t iox_wd[]     = { 000500 };                               /* wheel 0 */
static const uint16_t iox_floppy[] = { 001560 };                               /* wheel 0 */
static const uint16_t iox_scsi[]   = { 0, 0, 0, 0 };                           /* filled below */
static const uint16_t iox_scsi_v[] = { 0144300, 0144400, 0144500, 0144600 };   /* wheel 0-3 */
static const uint16_t iox_hdlc[]   = { 0, 001640, 001660, 001700, 001720 };    /* wheel 1-4 */
static const uint16_t iox_eth[]    = { 0140360, 0140364, 0140370, 0140374 };   /* wheel 0-3 */

/* The registry. is_disc controllers carry disk_slots; network controllers 0. */
static const ControllerDescriptor g_descriptors[] = {
    /* type        name      minW maxW  iox_base     span  slots is_disc bootable */
    { CTRL_FLOPPY, "floppy",  0,  0,  iox_floppy,     8,     3,  true,   true  },
    { CTRL_SMD,    "smd",     0,  0,  iox_smd,        8,     4,  true,   true  },
    /* ST506/8 inch Winchester (cards 3041/3038), ND-11.015.01 sec 3.1: disk
     * system 1 at IOX 500-507, 2 units (control word carries the unit in one
     * bit). Disk system 2 (510-517) exists in hardware but the machine layer's
     * mount table (wd_drives) has one global 2-slot pool, so only wheel 0 is
     * configurable. NOTE: IOX 500 is also the CDC cartridge disc - a machine
     * has one card or the other; validated below against runtime.cdc. */
    { CTRL_WINCHESTER, "wd",  0,  0,  iox_wd,         8,     2,  true,   true  },
    { CTRL_SCSI,   "scsi",    0,  3,  iox_scsi_v,   0100,    7,  true,   true  },
    { CTRL_HDLC,   "hdlc",    1,  4,  iox_hdlc,     020,     0,  false,  false },
    /* Ethernet II (68000 card), device_ethernet.c eth_create_device_strap. */
    { CTRL_ETHERNET, "eth",   0,  3,  iox_eth,        4,     0,  false,  false },
};
// clang-format on
static const int g_descriptor_count = (int)(sizeof(g_descriptors) / sizeof(g_descriptors[0]));

/* Silence the unused-array warning for the reserved zero table; kept for
 * symmetry/readability with iox_scsi_v. */
static const uint16_t *const mc_unused_iox = iox_scsi;

const ControllerDescriptor *mc_descriptor_for_type(CtrlType type)
{
    for (int i = 0; i < g_descriptor_count; i++)
    {
        if (g_descriptors[i].type == type)
        {
            return &g_descriptors[i];
        }
    }
    return NULL;
}

static const ControllerDescriptor *mc_descriptor_for_name(const char *name)
{
    if (!name)
    {
        return NULL;
    }
    for (int i = 0; i < g_descriptor_count; i++)
    {
        if (strcmp(g_descriptors[i].name, name) == 0)
        {
            return &g_descriptors[i];
        }
    }
    return NULL;
}

static CtrlType mc_ctrl_type_from_name(const char *name)
{
    const ControllerDescriptor *d = mc_descriptor_for_name(name);
    return d ? d->type : CTRL_NONE;
}

const char *mc_ctrl_type_name(CtrlType type)
{
    const ControllerDescriptor *d = mc_descriptor_for_type(type);
    return d ? d->name : "none";
}

/* ------------------------------------------------------------------ */
/* Small string helpers                                                */
/* ------------------------------------------------------------------ */
static void str_copy(char *dst, size_t dstlen, const char *src)
{
    if (!dstlen)
    {
        return;
    }
    snprintf(dst, dstlen, "%s", src ? src : "");
}

/* Trim leading/trailing ASCII whitespace in place; returns the start. */
static char *str_trim(char *s)
{
    if (!s)
    {
        return s;
    }
    while (*s && isspace((unsigned char)*s))
    {
        s++;
    }
    char *end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1]))
    {
        end--;
    }
    *end = '\0';
    return s;
}

static void str_lower(char *s)
{
    for (; *s; s++)
    {
        *s = (char)tolower((unsigned char)*s);
    }
}

static bool str_ieq(const char *a, const char *b)
{
    if (!a || !b)
    {
        return false;
    }
    while (*a && *b)
    {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
        {
            return false;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

/* Parse a yes/no/true/false/on/off/1/0 value. Returns -1 if unrecognized. */
static int parse_bool(const char *v)
{
    if (str_ieq(v, "yes") || str_ieq(v, "true") || str_ieq(v, "on") || str_ieq(v, "1"))
    {
        return 1;
    }
    if (str_ieq(v, "no") || str_ieq(v, "false") || str_ieq(v, "off") || str_ieq(v, "0"))
    {
        return 0;
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* Defaults                                                            */
/* ------------------------------------------------------------------ */
void mc_init_baseline(MachineConfig *cfg)
{
    if (!cfg)
    {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));

    cfg->cpu_type = 100;
    cfg->cpu_model = ND100;
    cfg->fpp_bits = 48;    /* standard 48-bit FPP; 32 selects the optional unit */
    cfg->rtc_wall = true;  /* real-time 20 ms RTC (default); rtc = ticks counts instructions instead */
    cfg->mms = 2;          /* MMS2, 16 page tables; mms = 1 is Paging System I for NORD TSS */

    cfg->terminalBaud = 9600.0; /* speed switch setting 7 */

    /* terminals 5-11 (console/0 is always present, not listed here) */
    int terms[] = {5, 6, 7, 8, 9, 10, 11};
    for (size_t i = 0; i < sizeof(terms) / sizeof(terms[0]); i++)
    {
        cfg->terminals[cfg->terminalCount++] = terms[i];
    }

    cfg->ptreader_enabled = true;
    cfg->ptpunch_enabled = true;
    cfg->lineprinter_enabled = true;

    cfg->boot.is_disc = true;
    cfg->boot.type = CTRL_SMD;
    cfg->boot.wheel = 0;
    cfg->boot.unit = 0;

    cfg->runtime.telnet_port = 0;
    cfg->runtime.telnet_console = false;
    cfg->runtime.throttle_mhz = 0.0;
    cfg->runtime.idle_count = -1;
    cfg->runtime.host_cpu_full = -1;
    str_copy(cfg->runtime.charset, sizeof(cfg->runtime.charset), "off");
    cfg->runtime.console_lf = -1;
    cfg->runtime.debugger_port = 0;
    cfg->runtime.trace = false;
    cfg->runtime.verbose = false;
    cfg->runtime.boot_status = true; /* shown unless boot_status = off (or --no-boot-status) */
    cfg->runtime.drum[0] = '\0';        /* no drum unless drum= (or --drum) given */
    cfg->runtime.cdc[0] = '\0';         /* no CDC  unless cdc=  (or --cdc)  given */
    cfg->runtime.memory_mb = 0;         /* unset -> default 4 MB (or whatever --memory set) */
    cfg->runtime.shell_enabled = false; /* interactive shell disabled by default */
    cfg->runtime.nd100_root[0] = '\0';  /* empty -> use current dir */
    cfg->runtime.script[0] = '\0';      /* no script file unless script= given */

    (void)mc_unused_iox;
}

void mc_set_defaults(MachineConfig *cfg)
{
    if (!cfg)
    {
        return;
    }
    mc_init_baseline(cfg);

    /* floppy.0 */
    McController *fl = &cfg->controllers[cfg->controllerCount++];
    fl->type = CTRL_FLOPPY;
    fl->wheel = 0;
    fl->enabled = true;
    fl->disks[0].present = true;
    fl->disks[0].media = SCSI_UNIT_HDD;
    str_copy(fl->disks[0].image, MC_PATH_LEN, "FLOPPY.IMG");

    /* smd.0 */
    McController *sm = &cfg->controllers[cfg->controllerCount++];
    sm->type = CTRL_SMD;
    sm->wheel = 0;
    sm->enabled = true;
    sm->disks[0].present = true;
    sm->disks[0].media = SCSI_UNIT_HDD;
    str_copy(sm->disks[0].image, MC_PATH_LEN, "SMD0.IMG");

    /* scsi.0 */
    McController *sc = &cfg->controllers[cfg->controllerCount++];
    sc->type = CTRL_SCSI;
    sc->wheel = 0;
    sc->enabled = true;
    sc->disks[0].present = true;
    sc->disks[0].media = SCSI_UNIT_HDD;
    str_copy(sc->disks[0].image, MC_PATH_LEN, "SCSI0.IMG");
}

/* ------------------------------------------------------------------ */
/* Autoload INI name from argv[0]                                      */
/* ------------------------------------------------------------------ */
void mc_default_ini_name(const char *argv0, char *outbuf, size_t outlen)
{
    if (!outbuf || !outlen)
    {
        return;
    }
    const char *base = argv0 ? argv0 : "nd100x";

    /* basename: last '/' or '\\' */
    const char *slash = strrchr(base, '/');
    const char *bslash = strrchr(base, '\\');
    if (bslash && (!slash || bslash > slash))
    {
        slash = bslash;
    }
    if (slash)
    {
        base = slash + 1;
    }

    char tmp[MC_PATH_LEN];
    str_copy(tmp, sizeof(tmp), base);

    /* strip a trailing ".exe" (case-insensitive) */
    size_t n = strlen(tmp);
    if (n > 4 && str_ieq(tmp + n - 4, ".exe"))
    {
        tmp[n - 4] = '\0';
    }

    if (tmp[0] == '\0')
    {
        str_copy(tmp, sizeof(tmp), "nd100x");
    }

    snprintf(outbuf, outlen, "%s.ini", tmp);
}

/* ------------------------------------------------------------------ */
/* INI parsing                                                         */
/* ------------------------------------------------------------------ */
/* Section kinds recognized while parsing. */
typedef enum
{
    SEC_NONE = 0,
    SEC_MACHINE,
    SEC_CONTROLLER,
    SEC_TERMINALS,
    SEC_PERIPHERAL,
    SEC_BOOT,
    SEC_RUNTIME,
    SEC_ND500,
    SEC_MFBUS,
    SEC_MFBUS_PART,
    SEC_OCTOBUS,
    SEC_ND5000,
    SEC_UNKNOWN
} SectionKind;

static int mc_err(char *err, size_t errlen, const char *path, int line, const char *fmt, ...)
    ND_PRINTF_FUNC(5, 6);

static int mc_err(char *err, size_t errlen, const char *path, int line, const char *fmt, ...)
{
    char msg[MC_ERR_LEN];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (err && errlen)
    {
        if (line > 0)
        {
            snprintf(err, errlen, "%s:%d  %s", path ? path : "?", line, msg);
        }
        else
        {
            snprintf(err, errlen, "%s  %s", path ? path : "?", msg);
        }
    }
    return 0; /* convenience: callers `return mc_err(...)` yields false */
}

/* Find (or create) the controller matching (type,wheel). Returns NULL if the
 * table is full. *created set true when a new entry was allocated. */
static McController *mc_get_controller(MachineConfig *cfg, CtrlType type, int wheel, bool *created)
{
    if (created)
    {
        *created = false;
    }
    for (int i = 0; i < cfg->controllerCount; i++)
    {
        if (cfg->controllers[i].type == type && cfg->controllers[i].wheel == wheel)
        {
            return &cfg->controllers[i];
        }
    }
    if (cfg->controllerCount >= MC_MAX_CONTROLLERS)
    {
        return NULL;
    }
    McController *c = &cfg->controllers[cfg->controllerCount++];
    memset(c, 0, sizeof(*c));
    c->type = type;
    c->wheel = wheel;
    c->enabled = true; /* a listed controller defaults to enabled */
    if (created)
    {
        *created = true;
    }
    return c;
}

McController *mc_find_or_add_controller(MachineConfig *cfg, CtrlType type, int wheel)
{
    return mc_get_controller(cfg, type, wheel, NULL);
}

bool mc_set_disk(MachineConfig *cfg, CtrlType type, int wheel, int unit, SCSIUnitType media,
                 const char *image)
{
    const ControllerDescriptor *d = mc_descriptor_for_type(type);
    if (!d || unit < 0 || unit >= d->disk_slots)
    {
        return false;
    }
    McController *ctl = mc_get_controller(cfg, type, wheel, NULL);
    if (!ctl)
    {
        return false;
    }
    ctl->enabled = true;
    ctl->disks[unit].present = true;
    ctl->disks[unit].media = media;
    str_copy(ctl->disks[unit].image, MC_PATH_LEN, image);
    return true;
}

/* Parse a "controller.<name>.<wheel>" section header. Returns false + message. */

/*
 * A page number, the way every ND manual and every MEM-CONF listing writes it:
 * OCTAL with a trailing B, decimal without. "004100B" is 2112, which is ND-100
 * byte address 0x420000.
 *
 * Returns false for anything that is not a whole number in the stated base, so a
 * typo becomes a configuration error rather than a silently different page.
 */
static bool mc_parse_page_number(const char *val, long *out)
{
    if (val == NULL || *val == '\0')
    {
        return false;
    }

    size_t len = strlen(val);
    char  *endp = NULL;
    long   n;
    /* At function scope, not inside the octal branch: endp points into buf and
     * is read after that branch ends. */
    char   buf[32];

    if (val[len - 1] == 'B' || val[len - 1] == 'b')
    {
        if (len - 1 >= sizeof(buf))
        {
            return false;
        }
        memcpy(buf, val, len - 1);
        buf[len - 1] = '\0';
        if (buf[0] == '\0')
        {
            return false;
        }
        n = strtol(buf, &endp, 8);
    }
    else
    {
        n = strtol(val, &endp, 10);
    }

    if (endp == NULL || *endp != '\0' || n < 0)
    {
        return false;
    }
    *out = n;
    return true;
}

/* The <n> of [nd5000.<n>] or [mfbus.part.<n>]. */
static bool mc_parse_index(const char *rest, long *out)
{
    char *endp = NULL;
    long  n = strtol(rest, &endp, 10);
    if (endp == NULL || *endp != '\0' || n < 0)
    {
        return false;
    }
    *out = n;
    return true;
}

static bool mc_parse_controller_header(const char *rest, CtrlType *type, int *wheel, char *err,
                                       size_t errlen, const char *path, int line)
{
    /* rest points past "controller." e.g. "scsi.0" */
    char buf[64];
    str_copy(buf, sizeof(buf), rest);
    char *dot = strrchr(buf, '.');
    if (!dot)
    {
        return mc_err(err, errlen, path, line,
                      "[controller.%s]: missing thumbwheel. Use [controller.<type>.<wheel>], e.g. "
                      "[controller.scsi.0].",
                      rest);
    }
    *dot = '\0';
    const char *type_name = buf;
    const char *wheel_str = dot + 1;

    const ControllerDescriptor *d = mc_descriptor_for_name(type_name);
    if (!d)
    {
        return mc_err(err, errlen, path, line,
                      "unknown controller type '%s'. Known types: floppy, smd, wd, scsi, hdlc, eth.",
                      type_name);
    }

    char *endp;
    long w = strtol(wheel_str, &endp, 10);
    if (*endp != '\0' || w < 0)
    {
        return mc_err(err, errlen, path, line, "[controller.%s.%s]: thumbwheel must be a number.",
                      type_name, wheel_str);
    }
    if (w < d->min_wheel || w > d->max_wheel)
    {
        return mc_err(err, errlen, path, line,
                      "[controller.%s.%ld]: thumbwheel %ld out of range for %s (%d-%d).", type_name,
                      w, w, type_name, d->min_wheel, d->max_wheel);
    }

    *type = d->type;
    *wheel = (int)w;
    return true;
}

/* Parse a diskN key for a disc controller. keyrest is the text after "disk". */
static bool mc_parse_disk_key(McController *c, const ControllerDescriptor *d, const char *keyrest,
                              const char *value, char *err, size_t errlen, const char *path,
                              int line)
{
    char *endp;
    long slot = strtol(keyrest, &endp, 10);
    if (*endp != '\0' || slot < 0)
    {
        return mc_err(err, errlen, path, line,
                      "[controller.%s.%d]: bad disk key 'disk%s'. Use disk0..disk%d.", d->name,
                      c->wheel, keyrest, d->disk_slots - 1);
    }
    if (slot >= d->disk_slots)
    {
        if (d->type == CTRL_SCSI && slot == 7)
        {
            return mc_err(err, errlen, path, line,
                          "[controller.scsi.%d] disk7: SCSI ID 7 is the controller itself. Valid "
                          "IDs are 0-6.",
                          c->wheel);
        }
        return mc_err(err, errlen, path, line,
                      "[controller.%s.%d] disk%ld: slot out of range. Valid: disk0..disk%d.",
                      d->name, c->wheel, slot, d->disk_slots - 1);
    }

    /* value = [media:]path. Media prefix only when the text before the first
     * ':' is a known media word (so a bare path, incl. "C:\..", stays a path). */
    SCSIUnitType media = SCSI_UNIT_HDD;
    const char *file = value;
    const char *colon = strchr(value, ':');
    const char *fslash = strchr(value, '/');
    if (colon && colon != value && (!fslash || colon < fslash))
    {
        char prefix[16];
        size_t plen = (size_t)(colon - value);
        if (plen < sizeof(prefix))
        {
            memcpy(prefix, value, plen);
            prefix[plen] = '\0';
            SCSIUnitType m = scsi_parse_unit_type(prefix);
            if (m != SCSI_UNIT_NONE)
            {
                media = m;
                file = colon + 1;
            }
            else
            {
                /* text before ':' looks like a media word but isn't known */
                return mc_err(err, errlen, path, line,
                              "[controller.%s.%d] disk%ld: unknown media '%s'. Use hdd, cdrom, "
                              "tape or floppy.",
                              d->name, c->wheel, slot, prefix);
            }
        }
    }
    if (*file == '\0')
    {
        return mc_err(err, errlen, path, line, "[controller.%s.%d] disk%ld: no image file given.",
                      d->name, c->wheel, slot);
    }

    c->disks[slot].present = true;
    c->disks[slot].media = media;
    str_copy(c->disks[slot].image, MC_PATH_LEN, file);
    return true;
}

bool mc_load_file(MachineConfig *cfg, const char *path, char *err, size_t errlen)
{
    if (!cfg || !path)
    {
        return false;
    }

    FILE *f = fopen(path, "r");
    if (!f)
    {
        return mc_err(err, errlen, path, 0, "cannot open config file (%s).", strerror(errno));
    }

    str_copy(cfg->source_path, sizeof(cfg->source_path), path);
    cfg->loaded_from_file = true;

    char line[512];
    int lineno = 0;

    SectionKind kind = SEC_NONE;
    CtrlType cur_type = CTRL_NONE;
    int cur_wheel = 0;
    McController *cur_ctrl = NULL;
    int cur_part = -1;     /* the <n> of the [mfbus.part.<n>] being parsed */
    int cur_nd5000 = -1;   /* index into cfg->nd5000[] of the [nd5000.<n>] being parsed */
    char periph_name[64] = {0};

    while (fgets(line, sizeof(line), f))
    {
        lineno++;

        /* strip comment (# or ;) and trim */
        char *p = line;
        for (char *c = line; *c; c++)
        {
            if (*c == '#' || *c == ';')
            {
                *c = '\0';
                break;
            }
        }
        p = str_trim(line);
        if (*p == '\0')
        {
            continue;
        }

        /* section header */
        if (*p == '[')
        {
            char *close = strchr(p, ']');
            if (!close)
            {
                fclose(f);
                return mc_err(err, errlen, path, lineno, "malformed section header (missing ']').");
            }
            *close = '\0';
            char *sec = str_trim(p + 1);
            str_lower(sec);

            cur_ctrl = NULL;
            cur_part = -1;
            cur_nd5000 = -1;
            if (str_ieq(sec, "machine"))
            {
                kind = SEC_MACHINE;
            }
            else if (str_ieq(sec, "terminals"))
            {
                kind = SEC_TERMINALS;
            }
            else if (str_ieq(sec, "boot"))
            {
                kind = SEC_BOOT;
            }
            else if (str_ieq(sec, "runtime"))
            {
                kind = SEC_RUNTIME;
            }
            else if (str_ieq(sec, "nd500"))
            {
                /* Naming the section is what enables the ND-500. A machine that
                 * mentions one wants one; "enabled = no" is still available for
                 * keeping a configuration around without building it. */
                kind = SEC_ND500;
                cfg->nd500.enabled = true;
            }
            else if (str_ieq(sec, "mfbus"))
            {
                /* Naming the section is what enables the pool, the same rule
                 * [nd500] already uses. */
                kind = SEC_MFBUS;
                cfg->mfbus.enabled = true;
            }
            else if (strncmp(sec, "mfbus.part.", 11) == 0)
            {
                long idx = 0;
                if (!mc_parse_index(sec + 11, &idx))
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno,
                                  "[%s]: part number must be a number, e.g. [mfbus.part.0].", sec);
                }
                if (idx >= MC_MFBUS_MAX_PARTS)
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno,
                                  "[%s]: part %ld out of range (0 to %d).", sec, idx,
                                  MC_MFBUS_MAX_PARTS - 1);
                }
                kind = SEC_MFBUS_PART;
                cur_part = (int)idx;
                if (cur_part >= cfg->mfbus.partCount)
                {
                    cfg->mfbus.partCount = cur_part + 1;
                }
                /* Default is access for all, matching DEFINE-MEMORY-CONFIGURATION. */
                cfg->mfbus.parts[cur_part].nd100 = true;
                cfg->mfbus.parts[cur_part].nd500_p = true;
                cfg->mfbus.parts[cur_part].nd500_d = true;
            }
            else if (str_ieq(sec, "controller.octobus.0") || str_ieq(sec, "octobus"))
            {
                /* The ND-100 is always station 1B, so presence is the whole
                 * configuration. Accepted under the controller naming scheme
                 * because that is where a reader will look for it. */
                kind = SEC_OCTOBUS;
                cfg->octobus.enabled = true;
            }
            else if (strncmp(sec, "nd5000.", 7) == 0)
            {
                long slot = 0;
                if (!mc_parse_index(sec + 7, &slot))
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno,
                                  "[%s]: CPU slot must be a number, e.g. [nd5000.1].", sec);
                }
                if (slot < 1 || slot > MC_ND5000_MAX_CPUS)
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno,
                                  "[%s]: CPU slot %ld out of range. The hardware has %d ND-5000 "
                                  "slots, 070B to 073B.",
                                  sec, slot, MC_ND5000_MAX_CPUS);
                }
                /* A duplicate slot is an error, exactly as a duplicate
                 * controller+thumbwheel is. */
                for (int i = 0; i < cfg->nd5000Count; i++)
                {
                    if (cfg->nd5000[i].slot == (int)slot)
                    {
                        fclose(f);
                        return mc_err(err, errlen, path, lineno,
                                      "[%s]: duplicate CPU slot. [nd5000.%ld] is already defined.",
                                      sec, slot);
                    }
                }
                if (cfg->nd5000Count >= MC_ND5000_MAX_CPUS)
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno, "too many ND-5000 CPUs (max %d).",
                                  MC_ND5000_MAX_CPUS);
                }
                kind = SEC_ND5000;
                cur_nd5000 = cfg->nd5000Count++;
                McNd5000 *c = &cfg->nd5000[cur_nd5000];
                c->slot = (int)slot;
                c->enabled = true;
                c->cpu_type = 5000;
                /* A section with no station gets 070B + (n-1). */
                c->station = MC_ND5000_STATION_FIRST + (int)slot - 1;
            }
            else if (strncmp(sec, "controller.", 11) == 0)
            {
                kind = SEC_CONTROLLER;
                if (!mc_parse_controller_header(sec + 11, &cur_type, &cur_wheel, err, errlen, path,
                                                lineno))
                {
                    fclose(f);
                    return false;
                }
                /* duplicate controller = duplicate (type,wheel) section */
                for (int i = 0; i < cfg->controllerCount; i++)
                {
                    if (cfg->controllers[i].type == cur_type &&
                        cfg->controllers[i].wheel == cur_wheel)
                    {
                        fclose(f);
                        return mc_err(err, errlen, path, lineno,
                                      "[controller.%s.%d]: duplicate controller. "
                                      "A '%s' controller on thumbwheel %d is already defined. "
                                      "Each controller+thumbwheel may appear only once.",
                                      mc_ctrl_type_name(cur_type), cur_wheel,
                                      mc_ctrl_type_name(cur_type), cur_wheel);
                    }
                }
                bool created = false;
                cur_ctrl = mc_get_controller(cfg, cur_type, cur_wheel, &created);
                if (!cur_ctrl)
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno, "too many controllers (max %d).",
                                  MC_MAX_CONTROLLERS);
                }
            }
            else if (strncmp(sec, "peripheral.", 11) == 0)
            {
                kind = SEC_PERIPHERAL;
                str_copy(periph_name, sizeof(periph_name), sec + 11);
            }
            else
            {
                fclose(f);
                return mc_err(err, errlen, path, lineno, "unknown section [%s].", sec);
            }
            continue;
        }

        /* key = value */
        char *eq = strchr(p, '=');
        if (!eq)
        {
            fclose(f);
            return mc_err(err, errlen, path, lineno, "expected 'key = value' (no '=' found).");
        }
        *eq = '\0';
        char *key = str_trim(p);
        char *val = str_trim(eq + 1);
        char keyl[64];
        str_copy(keyl, sizeof(keyl), key);
        str_lower(keyl);

        switch (kind)
        {
        case SEC_MACHINE:
            if (str_ieq(keyl, "cpu"))
            {
                /* Two spellings, both accepted:
                 *   a FAMILY NUMBER  100 | 110 | 120 - what every existing
                 *     .ini says, mapping exactly as it always did;
                 *   a MODEL NAME     ND100, ND110CX, ND120CX, ... - any model
                 *     the emulator actually implements. The CPU has known the
                 *     CX and CE variants all along; only the config could not
                 *     ask for one. --cputype could, which was the giveaway.
                 * A leading digit decides which, so no name can be mistaken
                 * for a number or the other way round. */
                char *ep;
                long c = strtol(val, &ep, 10);
                if (*ep == '\0' && val[0] != '\0')
                {
                    int mapped;
                    if (!mc_cpu_type_for_number((int)c, &mapped))
                    {
                        fclose(f);
                        return mc_err(err, errlen, path, lineno,
                                      "[machine] cpu = %s: must be 100, 110 or 120, or a "
                                      "model name such as ND110CX.",
                                      val);
                    }
                    cfg->cpu_type = (int)c;
                    cfg->cpu_model = mapped;
                }
                else
                {
                    CpuType t;
                    if (!cpumodel_from_name(val, &t))
                    {
                        fclose(f);
                        return mc_err(err, errlen, path, lineno,
                                      "[machine] cpu = %s: unknown CPU model. Use 100, 110 "
                                      "or 120, or a model name such as ND110CX.",
                                      val);
                    }
                    cfg->cpu_model = (int)t;
                    /* Keep the family number roughly right for anything that
                     * still reads it; the model is what gets installed. */
                    cfg->cpu_type = (t == ND120CX) ? 120
                                    : (t == ND110 || t == ND110CE || t == ND110CX || t == ND110PCX)
                                        ? 110
                                        : 100;
                }
            }
            else if (str_ieq(keyl, "fpp"))
            {
                char *ep;
                long b = strtol(val, &ep, 10);
                if (*ep != '\0' || (b != 32 && b != 48))
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno,
                                  "[machine] fpp = %s: must be 32 or 48.", val);
                }
                cfg->fpp_bits = (int)b;
            }
            else if (str_ieq(keyl, "rtc"))
            {
                if (str_ieq(val, "ticks"))
                {
                    cfg->rtc_wall = false;
                }
                else if (str_ieq(val, "wall"))
                {
                    cfg->rtc_wall = true;
                }
                else
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno,
                                  "[machine] rtc = %s: must be ticks or wall.", val);
                }
            }
            else if (str_ieq(keyl, "mms"))
            {
                /* The MMU paging system, the INI side of --mms: 1 = Paging
                 * System I (4 page tables; NORD-10, what NORD TSS needs - with
                 * MMS2 it hangs in its overlay loader), 2 = MMS2 (default). */
                char *ep;
                long m = strtol(val, &ep, 10);
                if (*ep != '\0' || (m != 1 && m != 2))
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno,
                                  "[machine] mms = %s: must be 1 or 2.", val);
                }
                cfg->mms = (int)m;
            }
            else
            {
                fclose(f);
                return mc_err(err, errlen, path, lineno, "[machine]: unknown key '%s'.", key);
            }
            break;

        case SEC_CONTROLLER:
        {
            if (!cur_ctrl)
            {
                break;
            }
            const ControllerDescriptor *d = mc_descriptor_for_type(cur_type);
            if (!d)
            {
                break;
            }
            if (str_ieq(keyl, "enabled"))
            {
                int b = parse_bool(val);
                if (b < 0)
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno,
                                  "[controller.%s.%d] enabled = %s: use yes or no.", d->name,
                                  cur_wheel, val);
                }
                cur_ctrl->enabled = (b == 1);
            }
            else if (strncmp(keyl, "format", 6) == 0 && d->is_disc &&
                     (d->type == CTRL_SMD || d->type == CTRL_WINCHESTER))
            {
                char *fend;
                long fslot = strtol(keyl + 6, &fend, 10);
                if (*fend != '\0' || fslot < 0 || fslot >= d->disk_slots)
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno, "[controller.%s.%d]: bad key '%s'. Use format0..format%d.",
                                  d->name, cur_ctrl->wheel, keyl, d->disk_slots - 1);
                }
                str_copy(cur_ctrl->format[fslot], sizeof(cur_ctrl->format[fslot]), val);
            }
            else if (strncmp(keyl, "disk", 4) == 0 && d->is_disc)
            {
                if (!mc_parse_disk_key(cur_ctrl, d, keyl + 4, val, err, errlen, path, lineno))
                {
                    fclose(f);
                    return false;
                }
            }
            else if (d->type == CTRL_HDLC && str_ieq(keyl, "mode"))
            {
                if (str_ieq(val, "server"))
                {
                    cur_ctrl->hdlc_is_server = true;
                    cur_ctrl->hdlc_is_serial = false;
                }
                else if (str_ieq(val, "client"))
                {
                    cur_ctrl->hdlc_is_server = false;
                    cur_ctrl->hdlc_is_serial = false;
                }
                else if (str_ieq(val, "serial") && HDLC_SERIAL_AVAILABLE)
                {
                    cur_ctrl->hdlc_is_server = false;
                    cur_ctrl->hdlc_is_serial = true;
                }
                else if (str_ieq(val, "serial"))
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno,
                                  "[controller.hdlc.%d] mode = serial: not available in this "
                                  "build (no host serial port).",
                                  cur_wheel);
                }
                else
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno,
                                  "[controller.hdlc.%d] mode = %s: use server, client or serial.",
                                  cur_wheel, val);
                }
            }
            else if (d->type == CTRL_HDLC && str_ieq(keyl, "device"))
            {
                str_copy(cur_ctrl->hdlc_device, MC_PATH_LEN, val);
            }
            else if (d->type == CTRL_HDLC && str_ieq(keyl, "baud"))
            {
                char *ep;
                long bd = strtol(val, &ep, 10);
                if (*ep != '\0' || bd <= 0 || bd > 100000000 ||
                    !hdlc_link_spec_is_valid_baud((int)bd))
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno,
                                  "[controller.hdlc.%d] baud = %s: use 1200 2400 4800 9600 19200 "
                                  "38400 57600 115200 230400 460800 or 921600.",
                                  cur_wheel, val);
                }
                cur_ctrl->hdlc_baud = (int)bd;
            }
            else if (d->type == CTRL_HDLC && str_ieq(keyl, "host"))
            {
                str_copy(cur_ctrl->hdlc_host, MC_PATH_LEN, val);
            }
            else if (d->type == CTRL_HDLC && str_ieq(keyl, "port"))
            {
                char *ep;
                long pt = strtol(val, &ep, 10);
                if (*ep != '\0' || pt <= 0 || pt > 65535)
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno,
                                  "[controller.hdlc.%d] port = %s: must be 1-65535.", cur_wheel,
                                  val);
                }
                cur_ctrl->hdlc_port = (int)pt;
            }
            else if (d->type == CTRL_ETHERNET && str_ieq(keyl, "net"))
            {
                str_copy(cur_ctrl->eth_net, MC_PATH_LEN, val);
            }
            else if (d->type == CTRL_ETHERNET && str_ieq(keyl, "bank"))
            {
                char *ep;
                long bk = strtol(val, &ep, 0);
                if (*ep != '\0' || bk < 0 || bk > 252 || (bk % 4) != 0)
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno,
                                  "[controller.eth.%d] bank = %s: must be 0-252, multiple of 4.",
                                  cur_wheel, val);
                }
                cur_ctrl->eth_bank = (int)bk;
            }
            else if (d->type == CTRL_ETHERNET && str_ieq(keyl, "trace"))
            {
                str_copy(cur_ctrl->eth_trace, MC_PATH_LEN, val);
            }
            else
            {
                fclose(f);
                return mc_err(err, errlen, path, lineno, "[controller.%s.%d]: unknown key '%s'.",
                              d->name, cur_wheel, key);
            }
            break;
        }

        case SEC_TERMINALS:
            if (str_ieq(keyl, "enabled"))
            {
                /* comma/space separated list of terminal numbers */
                cfg->terminalCount = 0;
                char *tok = strtok(val, ", \t");
                while (tok)
                {
                    char *ep;
                    long t = strtol(tok, &ep, 10);
                    if (*ep != '\0' || t < 0)
                    {
                        fclose(f);
                        return mc_err(err, errlen, path, lineno,
                                      "[terminals] enabled: '%s' is not a terminal number.", tok);
                    }
                    if (cfg->terminalCount >= MC_MAX_TERMINALS)
                    {
                        fclose(f);
                        return mc_err(err, errlen, path, lineno,
                                      "[terminals]: too many terminals (max %d).",
                                      MC_MAX_TERMINALS);
                    }
                    cfg->terminals[cfg->terminalCount++] = (int)t;
                    tok = strtok(NULL, ", \t");
                }
            }
            else if (str_ieq(keyl, "baud"))
            {
                /* The speeds of the ND-100 speed switch (ND-06.016.01 Appendix C.1.2,
                 * C.2.3), and 19200, which some later lines could run. */
                static const double speeds[] = {50,   75,   110,  134.5, 150,  200,  300,  600,
                                                1200, 1800, 2400, 4800,  9600, 19200};
                char *ep;
                double b = strtod(val, &ep);
                bool known = false;
                for (size_t k = 0; k < sizeof(speeds) / sizeof(speeds[0]); k++)
                {
                    if (b == speeds[k])
                    {
                        known = true;
                    }
                }
                if (*ep != '\0' || !known)
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno,
                                  "[terminals] baud: '%s' is not a line speed (50, 75, 110, "
                                  "134.5, 150, 200, 300, 600, 1200, 1800, 2400, 4800, 9600, 19200).",
                                  val);
                }
                cfg->terminalBaud = b;
            }
            else
            {
                fclose(f);
                return mc_err(err, errlen, path, lineno,
                              "[terminals]: unknown key '%s' (expected 'enabled' or 'baud').", key);
            }
            break;

        case SEC_PERIPHERAL:
        {
            bool *target = NULL;
            if (str_ieq(periph_name, "papertape-reader"))
            {
                target = &cfg->ptreader_enabled;
            }
            else if (str_ieq(periph_name, "papertape-punch"))
            {
                target = &cfg->ptpunch_enabled;
            }
            else if (str_ieq(periph_name, "lineprinter"))
            {
                target = &cfg->lineprinter_enabled;
            }
            else
            {
                fclose(f);
                return mc_err(err, errlen, path, lineno,
                              "unknown peripheral '%s'. Known: papertape-reader, papertape-punch, "
                              "lineprinter.",
                              periph_name);
            }
            if (str_ieq(keyl, "enabled"))
            {
                int b = parse_bool(val);
                if (b < 0)
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno,
                                  "[peripheral.%s] enabled = %s: use yes or no.", periph_name, val);
                }
                *target = (b == 1);
            }
            /* other peripheral keys (type/format) accepted but not yet applied */
            break;
        }

        case SEC_BOOT:
            if (str_ieq(keyl, "device"))
            {
                /* forms: <type>.<wheel>.<unit> | bpun:FILE | aout:FILE | none */
                if (str_ieq(val, "none"))
                {
                    /* No boot drive: the machine powers on with nothing loaded
                     * and the CPU at 0. For a program loaded some other way
                     * (a BPUN handed over later, the DAP debugger). */
                    cfg->boot.is_disc = false;
                    cfg->boot.file_boot_type = BOOT_NONE;
                    cfg->boot.file[0] = '\0';
                }
                else if (strncmp(val, "bpun:", 5) == 0)
                {
                    cfg->boot.is_disc = false;
                    cfg->boot.file_boot_type = BOOT_BPUN;
                    str_copy(cfg->boot.file, MC_PATH_LEN, val + 5);
                }
                else if (strncmp(val, "aout:", 5) == 0)
                {
                    cfg->boot.is_disc = false;
                    cfg->boot.file_boot_type = BOOT_AOUT;
                    str_copy(cfg->boot.file, MC_PATH_LEN, val + 5);
                }
                else if (str_ieq(val, "cdc"))
                {
                    /* The NORD TSS cartridge disc's LOAD button: sector 0 of
                     * the [runtime] cdc = FILE disc into core 0, start at 0.
                     * Not a controller slot, so no wheel/unit and no file. */
                    cfg->boot.is_disc = false;
                    cfg->boot.file_boot_type = BOOT_CDC;
                    cfg->boot.file[0] = '\0';
                }
                else
                {
                    char b[64];
                    str_copy(b, sizeof(b), val);
                    char *d1 = strchr(b, '.');
                    char *d2 = d1 ? strchr(d1 + 1, '.') : NULL;
                    if (!d1 || !d2)
                    {
                        fclose(f);
                        return mc_err(
                            err, errlen, path, lineno,
                            "[boot] device = %s: use <type>.<wheel>.<unit>, e.g. smd.0.0.", val);
                    }
                    *d1 = '\0';
                    *d2 = '\0';
                    CtrlType bt = mc_ctrl_type_from_name(b);
                    if (bt == CTRL_NONE)
                    {
                        fclose(f);
                        return mc_err(err, errlen, path, lineno,
                                      "[boot] device: unknown controller type '%s'.", b);
                    }
                    cfg->boot.is_disc = true;
                    cfg->boot.type = bt;
                    cfg->boot.wheel = (int)strtol(d1 + 1, NULL, 10);
                    cfg->boot.unit = (int)strtol(d2 + 1, NULL, 10);
                }
            }
            else
            {
                fclose(f);
                return mc_err(err, errlen, path, lineno,
                              "[boot]: unknown key '%s' (expected 'device').", key);
            }
            break;

        case SEC_ND500:
            if (str_ieq(keyl, "enabled"))
            {
                int b = parse_bool(val);
                if (b < 0)
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno, "[nd500] enabled = %s: use yes or no.",
                                  val);
                }
                cfg->nd500.enabled = (b == 1);
            }
            else if (str_ieq(keyl, "memory"))
            {
                char *ep;
                long m = strtol(val, &ep, 10);
                if (*ep != '\0' || m < 1 || m > 64)
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno,
                                  "[nd500] memory = %s: megabytes, 1 to 64.", val);
                }
                cfg->nd500.memory_mb = (int)m;
            }
            else if (str_ieq(keyl, "kernel"))
            {
                str_copy(cfg->nd500.kernel, MC_PATH_LEN, val);
            }
            else if (str_ieq(keyl, "pseg"))
            {
                str_copy(cfg->nd500.pseg, MC_PATH_LEN, val);
            }
            else if (str_ieq(keyl, "dseg"))
            {
                str_copy(cfg->nd500.dseg, MC_PATH_LEN, val);
            }
            else if (strncmp(keyl, "disk", 4) == 0 && keyl[4])
            {
                /* disk<N> = [ro:|rw:]<image>. Read-only is the DEFAULT, unlike
                 * the ND-100 disc slots: an NDIX root image is the one thing in
                 * this project that a mistake actually damages, and 4.3BSD
                 * writes to it the moment it boots. Say rw: to mean it. */
                char *ep;
                long n = strtol(keyl + 4, &ep, 10);
                if (*ep != '\0' || n < 0 || n >= MC_ND500_MAX_DISKS)
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno,
                                  "[nd500] unknown key '%s'. Disc slots are disk0 to disk%d.", key,
                                  MC_ND500_MAX_DISKS - 1);
                }
                const char *img = val;
                bool writable = false;
                if (strncmp(val, "rw:", 3) == 0)
                {
                    img = val + 3;
                    writable = true;
                }
                else if (strncmp(val, "ro:", 3) == 0)
                {
                    img = val + 3;
                    writable = false;
                }
                str_copy(cfg->nd500.disks[n], MC_PATH_LEN, img);
                cfg->nd500.disk_writable[n] = writable;
            }
            else
            {
                fclose(f);
                return mc_err(err, errlen, path, lineno,
                              "[nd500]: unknown key '%s'. Known keys: enabled, memory, "
                              "kernel, pseg, dseg, disk0-disk%d.",
                              key, MC_ND500_MAX_DISKS - 1);
            }
            break;

        case SEC_MFBUS:
            if (str_ieq(keyl, "enabled"))
            {
                int b = parse_bool(val);
                if (b < 0)
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno, "[mfbus] enabled = %s: use yes or no.",
                                  val);
                }
                cfg->mfbus.enabled = (b == 1);
            }
            else if (str_ieq(keyl, "size"))
            {
                char *ep;
                long m = strtol(val, &ep, 10);
                /* A real system is the sum of its RAM cards, each 4, 8 or 16 MB
                 * (ND-05.020.01 T23). The ceiling here is the emulator's, not
                 * the hardware's: the MFbus channel addresses 2 GB. */
                if (*ep != '\0' || m < 1 || m > 2048)
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno,
                                  "[mfbus] size = %s: megabytes, 1 to 2048.", val);
                }
                cfg->mfbus.size_mb = (int)m;
            }
            else if (str_ieq(keyl, "base_page"))
            {
                long pg = 0;
                if (!mc_parse_page_number(val, &pg))
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno,
                                  "[mfbus] base_page = %s: an ND-100 page number. Octal takes a "
                                  "trailing B (004100B), decimal none (2112).",
                                  val);
                }
                cfg->mfbus.base_page = (int)pg;
                cfg->mfbus.base_page_set = true;
            }
            else
            {
                fclose(f);
                return mc_err(err, errlen, path, lineno,
                              "[mfbus]: unknown key '%s'. Known keys: enabled, size, base_page.",
                              key);
            }
            break;

        case SEC_MFBUS_PART:
            if (cur_part < 0)
            {
                break;
            }
            if (str_ieq(keyl, "pages"))
            {
                char *ep;
                long n = strtol(val, &ep, 10);
                if (*ep != '\0' || n < 1)
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno,
                                  "[mfbus.part.%d] pages = %s: a page count, 1 or more.", cur_part,
                                  val);
                }
                cfg->mfbus.parts[cur_part].pages = (int)n;
            }
            else if (str_ieq(keyl, "nd100") || str_ieq(keyl, "nd500_p") ||
                     str_ieq(keyl, "nd500_d"))
            {
                int b = parse_bool(val);
                if (b < 0)
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno,
                                  "[mfbus.part.%d] %s = %s: use yes or no.", cur_part, key, val);
                }
                if (str_ieq(keyl, "nd100"))
                {
                    /* A part with nd100 = no is memory the ND-100 cannot reach,
                     * which is how a pool larger than the ND-100's 32 MB view is
                     * expressed. */
                    cfg->mfbus.parts[cur_part].nd100 = (b == 1);
                }
                else if (str_ieq(keyl, "nd500_p"))
                {
                    cfg->mfbus.parts[cur_part].nd500_p = (b == 1);
                }
                else
                {
                    cfg->mfbus.parts[cur_part].nd500_d = (b == 1);
                }
            }
            else
            {
                fclose(f);
                return mc_err(err, errlen, path, lineno,
                              "[mfbus.part.%d]: unknown key '%s'. Known keys: pages, nd100, "
                              "nd500_p, nd500_d.",
                              cur_part, key);
            }
            break;

        case SEC_OCTOBUS:
            if (str_ieq(keyl, "enabled"))
            {
                int b = parse_bool(val);
                if (b < 0)
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno,
                                  "[controller.octobus.0] enabled = %s: use yes or no.", val);
                }
                cfg->octobus.enabled = (b == 1);
            }
            else
            {
                fclose(f);
                return mc_err(err, errlen, path, lineno,
                              "[controller.octobus.0]: unknown key '%s'. The ND-100 is always "
                              "station 1B, so the only key is enabled.",
                              key);
            }
            break;

        case SEC_ND5000:
        {
            if (cur_nd5000 < 0)
            {
                break;
            }
            McNd5000 *c = &cfg->nd5000[cur_nd5000];
            if (str_ieq(keyl, "enabled"))
            {
                int b = parse_bool(val);
                if (b < 0)
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno,
                                  "[nd5000.%d] enabled = %s: use yes or no.", c->slot, val);
                }
                c->enabled = (b == 1);
            }
            else if (str_ieq(keyl, "station"))
            {
                long st = 0;
                if (!mc_parse_page_number(val, &st))
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno,
                                  "[nd5000.%d] station = %s: a station number. Octal takes a "
                                  "trailing B (070B), decimal none (56).",
                                  c->slot, val);
                }
                if (st < MC_ND5000_STATION_FIRST || st > MC_ND5000_STATION_LAST)
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno,
                                  "[nd5000.%d] station = %s: out of range. ND-5000 CPUs are at "
                                  "070B to 073B (%d to %d decimal); other numbers belong to other "
                                  "devices.",
                                  c->slot, val, MC_ND5000_STATION_FIRST, MC_ND5000_STATION_LAST);
                }
                /* Two CPUs on one station is an error: on the real bus they
                 * would answer each other's messages. */
                for (int i = 0; i < cfg->nd5000Count; i++)
                {
                    if (i != cur_nd5000 && cfg->nd5000[i].station == (int)st)
                    {
                        fclose(f);
                        return mc_err(err, errlen, path, lineno,
                                      "[nd5000.%d] station = %s: already used by [nd5000.%d]. "
                                      "Each octobus station may appear only once.",
                                      c->slot, val, cfg->nd5000[i].slot);
                    }
                }
                c->station = (int)st;
            }
            else if (str_ieq(keyl, "base_page"))
            {
                long pg = 0;
                if (!mc_parse_page_number(val, &pg))
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno,
                                  "[nd5000.%d] base_page = %s: an ND-100 page number. Octal takes "
                                  "a trailing B (004100B), decimal none (2112).",
                                  c->slot, val);
                }
                c->base_page = (int)pg;
                c->base_page_set = true;
            }
            else if (str_ieq(keyl, "cpu_type"))
            {
                char *ep;
                long t = strtol(val, &ep, 10);
                if (*ep != '\0' || (t != 500 && t != 5000))
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno,
                                  "[nd5000.%d] cpu_type = %s: 500 or 5000.", c->slot, val);
                }
                c->cpu_type = (int)t;
            }
            else if (str_ieq(keyl, "kernel"))
            {
                str_copy(c->kernel, MC_PATH_LEN, val);
            }
            else if (str_ieq(keyl, "pseg"))
            {
                str_copy(c->pseg, MC_PATH_LEN, val);
            }
            else if (str_ieq(keyl, "dseg"))
            {
                str_copy(c->dseg, MC_PATH_LEN, val);
            }
            else if (strncmp(keyl, "disk", 4) == 0 && keyl[4])
            {
                char *ep;
                long n = strtol(keyl + 4, &ep, 10);
                if (*ep != '\0' || n < 0 || n >= MC_ND500_MAX_DISKS)
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno,
                                  "[nd5000.%d] unknown key '%s'. Disc slots are disk0 to disk%d.",
                                  c->slot, key, MC_ND500_MAX_DISKS - 1);
                }
                /* Read-only by DEFAULT, as [nd500] has it: an NDIX root image is
                 * the one thing here a mistake actually damages. */
                const char *img = val;
                bool writable = false;
                if (strncmp(val, "rw:", 3) == 0)
                {
                    img = val + 3;
                    writable = true;
                }
                else if (strncmp(val, "ro:", 3) == 0)
                {
                    img = val + 3;
                }
                str_copy(c->disks[n], MC_PATH_LEN, img);
                c->disk_writable[n] = writable;
            }
            else
            {
                fclose(f);
                return mc_err(err, errlen, path, lineno,
                              "[nd5000.%d]: unknown key '%s'. Known keys: enabled, station, "
                              "base_page, cpu_type, kernel, pseg, dseg, disk0-disk%d.",
                              c->slot, key, MC_ND500_MAX_DISKS - 1);
            }
            break;
        }

        case SEC_RUNTIME:
            if (str_ieq(keyl, "telnet"))
            {
                cfg->runtime.telnet_port = (int)strtol(val, NULL, 10);
            }
            else if (str_ieq(keyl, "telnet_console"))
            {
                int b = parse_bool(val);
                if (b < 0)
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno,
                                  "[runtime] telnet_console = %s: must be on or off.", val);
                }
                cfg->runtime.telnet_console = (b == 1);
            }
            else if (str_ieq(keyl, "throttle"))
            {
                cfg->runtime.throttle_mhz = strtod(val, NULL);
            }
            else if (str_ieq(keyl, "host_cpu"))
            {
                if (str_ieq(val, "full"))
                {
                    cfg->runtime.host_cpu_full = 1;
                }
                else if (str_ieq(val, "low"))
                {
                    cfg->runtime.host_cpu_full = 0;
                }
                else
                {
                    fprintf(stderr, "nd100x: [runtime] host_cpu = %s - must be low or full\n", val);
                }
            }
            else if (str_ieq(keyl, "idle_count"))
            {
                long n = strtol(val, NULL, 10);
                cfg->runtime.idle_count = (n < 0) ? 0 : (int)n;
            }
            else if (str_ieq(keyl, "charset"))
            {
                str_copy(cfg->runtime.charset, sizeof(cfg->runtime.charset), val);
            }
            else if (str_ieq(keyl, "console_lf"))
            {
                if (str_ieq(val, "cr"))
                {
                    cfg->runtime.console_lf = 0;
                }
                else if (str_ieq(val, "lf"))
                {
                    cfg->runtime.console_lf = 1;
                }
                else
                {
                    fprintf(stderr, "nd100x: [runtime] console_lf = %s - must be cr or lf\n", val);
                }
            }
            else if (str_ieq(keyl, "printdir"))
            {
                str_copy(cfg->runtime.printdir, MC_PATH_LEN, val);
            }
            else if (str_ieq(keyl, "tapedir"))
            {
                str_copy(cfg->runtime.tapedir, MC_PATH_LEN, val);
            }
            else if (str_ieq(keyl, "debugger"))
            {
                cfg->runtime.debugger_port = (int)strtol(val, NULL, 10);
            }
            else if (str_ieq(keyl, "trace"))
            {
                int b = parse_bool(val);
                cfg->runtime.trace = (b == 1);
            }
            else if (str_ieq(keyl, "verbose"))
            {
                int b = parse_bool(val);
                cfg->runtime.verbose = (b == 1);
            }
            else if (str_ieq(keyl, "boot_status"))
            {
                int b = parse_bool(val);
                if (b < 0)
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno,
                                  "[runtime] boot_status = %s: must be on or off.", val);
                }
                cfg->runtime.boot_status = (b == 1);
            }
            else if (str_ieq(keyl, "trace_nd110"))
            {
                /* on = stdout, off = none, anything else = output file (same as --trace-nd110). */
                int b = parse_bool(val);
                if (b == 0)
                {
                    cfg->runtime.trace_nd110[0] = '\0';
                }
                else
                {
                    str_copy(cfg->runtime.trace_nd110, MC_PATH_LEN, b == 1 ? "on" : val);
                }
            }
            else if (str_ieq(keyl, "mon_log"))
            {
                /* the monitor-call log of shell mode (same as --mon-log=FILE); off = none */
                if (parse_bool(val) == 0)
                {
                    cfg->runtime.mon_log[0] = 0;
                }
                else
                {
                    str_copy(cfg->runtime.mon_log, MC_PATH_LEN, val);
                }
            }
            else if (str_ieq(keyl, "trace_float"))
            {
                /* on = stdout, off = none, anything else = output file (same as --trace-float). */
                int b = parse_bool(val);
                if (b == 0)
                {
                    cfg->runtime.trace_float[0] = '\0';
                }
                else
                {
                    str_copy(cfg->runtime.trace_float, MC_PATH_LEN, b == 1 ? "on" : val);
                }
            }
            else if (str_ieq(keyl, "record_code") || str_ieq(keyl, "record_writes"))
            {
                /* the recorder (src/cpu/cpu_recorder.h); off = none */
                char *const dst = str_ieq(keyl, "record_code") ? cfg->runtime.record_code
                                                              : cfg->runtime.record_writes;
                if (parse_bool(val) == 0)
                {
                    dst[0] = '\0';
                }
                else
                {
                    str_copy(dst, MC_PATH_LEN, val);
                }
            }
            else if (str_ieq(keyl, "ring_at_pf") || str_ieq(keyl, "ring_at_clpt"))
            {
                char *ep;
                long n = strtol(val, &ep, 10);
                if (ep == val || *ep != '\0' || n < 0)
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno,
                                  "[runtime] %s = %s: expect a count (0 = off).", key, val);
                }
                if (str_ieq(keyl, "ring_at_pf"))
                {
                    cfg->runtime.ring_at_pf = n;
                }
                else
                {
                    cfg->runtime.ring_at_clpt = n;
                }
            }
            else if (str_ieq(keyl, "log"))
            {
                /* Log levels (same syntax as --log). Stored, not applied: the
                 * frontend applies it, then the CLI value on top. */
                str_copy(cfg->runtime.log_spec, sizeof(cfg->runtime.log_spec), val);
            }
            else if (str_ieq(keyl, "drum"))
            {
                /* NORD TSS swapping-drum image path; feeds config.drumFile (same as --drum). */
                str_copy(cfg->runtime.drum, MC_PATH_LEN, val);
            }
            else if (str_ieq(keyl, "cdc"))
            {
                /* NORD TSS CDC system-disc image path; feeds config.cdcFile (same as --cdc). */
                str_copy(cfg->runtime.cdc, MC_PATH_LEN, val);
            }
            else if (str_ieq(keyl, "memory"))
            {
                /* Installed main memory in MB, integer 1..16 (same range as --memory). Reject
                 * non-integer / out-of-range - no silent clamp. */
                char *ep;
                long mb = strtol(val, &ep, 10);
                if (*ep != '\0' || mb < 1 || mb > 16)
                {
                    fclose(f);
                    return mc_err(err, errlen, path, lineno,
                                  "[runtime] memory = %s: must be an integer 1..16 (megabytes).",
                                  val);
                }
                cfg->runtime.memory_mb = (int)mb;
            }
            else if (str_ieq(keyl, "shell"))
            {
                /* Interactive shell mode (--monitor / --shell equivalent) */
                int b = parse_bool(val);
                cfg->runtime.shell_enabled = (b == 1);
            }
            else if (str_ieq(keyl, "nd100_root"))
            {
                /* Directory for BPUN/PROG files in shell mode */
                str_copy(cfg->runtime.nd100_root, MC_PATH_LEN, val);
            }
            else if (str_ieq(keyl, "script"))
            {
                /* Script file to execute in shell mode */
                str_copy(cfg->runtime.script, MC_PATH_LEN, val);
            }
            else
            {
                fclose(f);
                return mc_err(err, errlen, path, lineno, "[runtime]: unknown key '%s'.", key);
            }
            break;

        case SEC_NONE:
            fclose(f);
            return mc_err(err, errlen, path, lineno, "key '%s' appears before any [section].", key);

        default:
            break;
        }
    }

    fclose(f);
    return true;
}

/* ------------------------------------------------------------------ */
/* Validation                                                          */
/* ------------------------------------------------------------------ */
/* Reserved IOX ranges of the always-present core devices, for overlap checks. */
typedef struct
{
    uint16_t base;
    int span;
    const char *name;
} IoxRange;
static const IoxRange g_core_ranges[] = {
    {001570, 8, "rtc"},
    {000300, 8, "console"},
    {000400, 4, "papertape-reader"},
    {000410, 4, "papertape-punch"},
    {000430, 4, "lineprinter"},
};

static bool ranges_overlap(uint16_t a, int aspan, uint16_t b, int bspan)
{
    uint32_t a0 = a;
    uint32_t a1 = a + (uint32_t)aspan;
    uint32_t b0 = b;
    uint32_t b1 = b + (uint32_t)bspan;
    return a0 < b1 && b0 < a1;
}

/* The [boot] part of MachineConfig_Validate(): a disc boot device must be
 * an enabled, bootable controller with an image on the chosen unit. */
static bool validate_boot_device(const MachineConfig *cfg, char *err, size_t errlen,
                                 const char *path)
{
    if (!cfg->boot.is_disc && cfg->boot.file_boot_type == BOOT_CDC && !cfg->runtime.cdc[0])
    {
        return mc_err(err, errlen, path, 0,
                      "[boot] device = cdc: needs the cartridge disc, [runtime] cdc = FILE.");
    }
    if (cfg->boot.is_disc)
    {
        const ControllerDescriptor *d = mc_descriptor_for_type(cfg->boot.type);
        if (!d || !d->bootable)
        {
            return mc_err(err, errlen, path, 0, "[boot] device: '%s' is not a bootable controller.",
                          mc_ctrl_type_name(cfg->boot.type));
        }
        /* find the enabled controller instance */
        const McController *bc = NULL;
        for (int i = 0; i < cfg->controllerCount; i++)
        {
            if (cfg->controllers[i].type == cfg->boot.type &&
                cfg->controllers[i].wheel == cfg->boot.wheel)
            {
                bc = &cfg->controllers[i];
                break;
            }
        }
        if (!bc || !bc->enabled)
        {
            return mc_err(err, errlen, path, 0,
                          "[boot] device = %s.%d.%d: no enabled %s controller on thumbwheel %d.",
                          d->name, cfg->boot.wheel, cfg->boot.unit, d->name, cfg->boot.wheel);
        }
        if (cfg->boot.unit < 0 || cfg->boot.unit >= d->disk_slots)
        {
            return mc_err(err, errlen, path, 0,
                          "[boot] device = %s.%d.%d: unit %d out of range (0-%d).", d->name,
                          cfg->boot.wheel, cfg->boot.unit, cfg->boot.unit, d->disk_slots - 1);
        }
        if (!bc->disks[cfg->boot.unit].present)
        {
            return mc_err(err, errlen, path, 0,
                          "[boot] device = %s.%d.%d: that unit has no image. "
                          "Add 'disk%d = FILE' to [controller.%s.%d], or boot a different device.",
                          d->name, cfg->boot.wheel, cfg->boot.unit, cfg->boot.unit, d->name,
                          cfg->boot.wheel);
        }
        if (cfg->boot.type == CTRL_SCSI && bc->disks[cfg->boot.unit].media != SCSI_UNIT_HDD)
        {
            return mc_err(err, errlen, path, 0,
                          "[boot] device = scsi.%d.%d: media is '%s' but only 'hdd' can boot.",
                          cfg->boot.wheel, cfg->boot.unit,
                          scsi_unit_type_name(bc->disks[cfg->boot.unit].media));
        }
    }

    return true;
}

bool mc_validate(const MachineConfig *cfg, char *err, size_t errlen)
{
    if (!cfg)
    {
        return false;
    }
    const char *path = cfg->loaded_from_file ? cfg->source_path : "(defaults)";

    /* Gather IOX ranges of every enabled controller, checking overlap as we go
     * (against core devices and each other). */
    IoxRange used[MC_MAX_CONTROLLERS + 8];
    int used_count = 0;
    for (size_t i = 0; i < sizeof(g_core_ranges) / sizeof(g_core_ranges[0]); i++)
    {
        used[used_count++] = g_core_ranges[i];
    }

    for (int i = 0; i < cfg->controllerCount; i++)
    {
        const McController *c = &cfg->controllers[i];
        if (!c->enabled)
        {
            continue;
        }
        const ControllerDescriptor *d = mc_descriptor_for_type(c->type);
        if (!d)
        {
            continue;
        }
        if (c->wheel < d->min_wheel || c->wheel > d->max_wheel)
        {
            return mc_err(err, errlen, path, 0,
                          "%s controller on thumbwheel %d out of range (%d-%d).", d->name, c->wheel,
                          d->min_wheel, d->max_wheel);
        }

        /* The Winchester card and the CDC cartridge disc both answer IOX
         * 500-507 (ND-11.015.01 sec 3.1) - a machine has one or the other. */
        if (c->type == CTRL_WINCHESTER && cfg->runtime.cdc[0])
        {
            return mc_err(err, errlen, path, 0,
                          "IOX address clash: [controller.wd.0] and [runtime] cdc both "
                          "answer IOX 0500-0507. A machine has one card or the other - "
                          "remove one of them.");
        }

        uint16_t base = d->iox_base[c->wheel];
        for (int j = 0; j < used_count; j++)
        {
            if (ranges_overlap(base, d->iox_span, used[j].base, used[j].span))
            {
                return mc_err(err, errlen, path, 0,
                              "IOX address clash: '%s' on thumbwheel %d (0%o-0%o) overlaps '%s'. "
                              "Move one controller to another thumbwheel.",
                              d->name, c->wheel, base, base + d->iox_span - 1, used[j].name);
            }
        }
        used[used_count].base = base;
        used[used_count].span = d->iox_span;
        used[used_count].name = d->name;
        used_count++;

        /* SCSI: booting/using needs implemented media (hdd only today) */
        for (int s = 0; s < d->disk_slots; s++)
        {
            if (c->disks[s].present && c->type == CTRL_SCSI && c->disks[s].media != SCSI_UNIT_HDD)
            {
                /* non-hdd media is accepted but flagged as not-yet-usable at
                 * boot time; not a hard error here. */
            }
        }
    }

    /*
     * ND-5000 CPUs: every CPU's ND-500 address zero must be the SAME ND-100
     * page, for now.
     *
     * SINTRAN stores this value PER CPU - DEFMC writes a CPU datafield and
     * GCPUDF indexes an array - so the .ini allows a per-CPU base_page. But on
     * all available evidence every CPU is given the SAME value, and nothing read
     * so far shows a system where they differ. Whether they ever CAN differ is
     * an open question with an experiment attached, not a settled fact.
     *
     * So a configuration that sets them differently is REFUSED rather than
     * quietly built. Two CPUs with different address zeros over one shared pool
     * would place every shared structure at two different ND-500 addresses, and
     * the resulting corruption would look like a memory bug anywhere but here.
     * When the question is settled, this check is what gets relaxed.
     */
    {
        const McNd5000 *first_set = NULL;
        for (int i = 0; i < cfg->nd5000Count; i++)
        {
            if (!cfg->nd5000[i].base_page_set)
            {
                continue;
            }
            if (first_set == NULL)
            {
                first_set = &cfg->nd5000[i];
                continue;
            }
            if (cfg->nd5000[i].base_page != first_set->base_page)
            {
                return mc_err(err, errlen, path, 0,
                              "[nd5000.%d] base_page = %o differs from [nd5000.%d] base_page = %o. "
                              "Every ND-5000 must currently share one ND-500 address zero: SINTRAN "
                              "stores it per CPU, but whether the values may differ is unsettled, "
                              "and two different address zeros over one shared pool would place "
                              "every shared structure at two different ND-500 addresses. Omit "
                              "base_page on each CPU to inherit [mfbus] base_page.",
                              cfg->nd5000[i].slot, (unsigned)cfg->nd5000[i].base_page,
                              first_set->slot, (unsigned)first_set->base_page);
            }
        }

        /* A per-CPU base_page that disagrees with the pool's own is the same
         * mistake wearing a different hat. */
        if (first_set != NULL && cfg->mfbus.base_page_set &&
            first_set->base_page != cfg->mfbus.base_page)
        {
            return mc_err(err, errlen, path, 0,
                          "[nd5000.%d] base_page = %o differs from [mfbus] base_page = %o. "
                          "Until per-CPU address zeros are settled they must agree; omit the "
                          "per-CPU key to inherit the pool's.",
                          first_set->slot, (unsigned)first_set->base_page,
                          (unsigned)cfg->mfbus.base_page);
        }
    }

    /* An ND-5000 with no pool to run out of is a configuration that cannot
     * work: the ND-5000 has no private memory at all (ND-05.020.01 T40), so
     * without [mfbus] it has nowhere to execute. */
    if (cfg->nd5000Count > 0 && !cfg->mfbus.enabled)
    {
        int enabled_cpus = 0;
        for (int i = 0; i < cfg->nd5000Count; i++)
        {
            if (cfg->nd5000[i].enabled)
            {
                enabled_cpus++;
            }
        }
        if (enabled_cpus > 0)
        {
            return mc_err(err, errlen, path, 0,
                          "%d ND-5000 CPU(s) are enabled but there is no [mfbus] section. The "
                          "ND-5000 has no private memory - it executes out of the shared MFbus "
                          "pool - so it has nowhere to run without one.",
                          enabled_cpus);
        }
    }

    /*
     * PER-CPU BOOT MATERIAL IS ACCEPTED IN THE SCHEMA BUT NOT YET HONOURED.
     *
     * Each [nd5000.N] may name its own kernel, segments and disc images,
     * because that is what the hardware allows and what the schema should
     * express. The ND-500 side does not yet serve them per CPU: its host
     * interface (nd500_host.h) is one set of block devices and one console for
     * the whole process, and its own comment says so - "ONE HOST PER PROCESS
     * ... Revisit only if a second ND-500 ever has to exist side by side".
     *
     * So a configuration giving TWO enabled CPUs their own boot material is
     * refused rather than built. Building it would quietly serve both CPUs the
     * same disc, and a second guest silently reading the first one's root
     * filesystem is a corruption that looks like anything except a
     * configuration error.
     *
     * ONE CPU with boot material is fine, and is the NDIX case that works
     * today. This check is what gets relaxed when the host interface becomes
     * per instance.
     */
    {
        int with_material = 0;
        int first_slot = 0;
        int second_slot = 0;
        for (int i = 0; i < cfg->nd5000Count; i++)
        {
            const McNd5000 *c = &cfg->nd5000[i];
            if (!c->enabled)
            {
                continue;
            }
            bool has_material = (c->kernel[0] != '\0') || (c->pseg[0] != '\0') ||
                                (c->dseg[0] != '\0');
            for (int d = 0; !has_material && d < MC_ND500_MAX_DISKS; d++)
            {
                if (c->disks[d][0] != '\0')
                {
                    has_material = true;
                }
            }
            if (!has_material)
            {
                continue;
            }
            with_material++;
            if (with_material == 1)
            {
                first_slot = c->slot;
            }
            else if (with_material == 2)
            {
                second_slot = c->slot;
            }
        }
        if (with_material > 1)
        {
            return mc_err(err, errlen, path, 0,
                          "[nd5000.%d] and [nd5000.%d] both specify their own kernel or disc "
                          "images. The ND-500 host interface currently serves ONE set of block "
                          "devices and one console for the whole process, so both CPUs would be "
                          "given the same disc - a second guest reading the first one's root "
                          "filesystem. Give boot material to one CPU only.",
                          first_slot, second_slot);
        }
    }

    /* Boot device sanity. */
    return validate_boot_device(cfg, err, errlen, path);
}

/* ------------------------------------------------------------------ */
/* Pretty printer (--show-config)                                      */
/* ------------------------------------------------------------------ */
void mc_print(const MachineConfig *cfg, FILE *out)
{
    if (!cfg || !out)
    {
        return;
    }
    fprintf(out, "Machine configuration (%s):\n",
            cfg->loaded_from_file ? cfg->source_path : "built-in defaults");
    fprintf(out, "  CPU: %s\n", cpumodel_display_name((CpuType)cfg->cpu_model));
    fprintf(out, "  FPP: %d-bit\n", cfg->fpp_bits);
    fprintf(out, "  RTC: %s\n", cfg->rtc_wall ? "wall-clock 20 ms" : "instruction ticks");
    fprintf(out, "  MMS: %s\n", cfg->mms == 1 ? "1 (Paging System I, 4 page tables)" : "2 (16 page tables)");

    fprintf(out, "  Controllers:\n");
    for (int i = 0; i < cfg->controllerCount; i++)
    {
        const McController *c = &cfg->controllers[i];
        const ControllerDescriptor *d = mc_descriptor_for_type(c->type);
        if (!d)
        {
            continue;
        }
        uint16_t base = d->iox_base[c->wheel];
        fprintf(out, "    %-7s wheel %d  IOX 0%o-0%o  %s\n", d->name, c->wheel, base,
                base + d->iox_span - 1, c->enabled ? "enabled" : "disabled");
        if (d->is_disc)
        {
            for (int s = 0; s < d->disk_slots; s++)
            {
                if (c->disks[s].present)
                {
                    if (c->type == CTRL_SCSI)
                    {
                        fprintf(out, "        disk%d = %s:%s\n", s,
                                scsi_unit_type_name(c->disks[s].media), c->disks[s].image);
                    }
                    else
                    {
                        fprintf(out, "        disk%d = %s\n", s, c->disks[s].image);
                    }
                }
            }
        }
        else if (c->type == CTRL_ETHERNET)
        {
            /* bank 0 = unset: the card uses 16 + 4 * thumbwheel (device_ethernet.c) */
            fprintf(out, "        net %s, bank %d%s%s%s\n", c->eth_net[0] ? c->eth_net : "none",
                    (c->eth_bank != 0) ? c->eth_bank : 16 + (4 * c->wheel),
                    (c->eth_bank != 0) ? "" : " (default)", c->eth_trace[0] ? ", trace " : "",
                    c->eth_trace);
        }
        else if (c->type == CTRL_HDLC)
        {
            if (c->hdlc_is_serial)
            {
                fprintf(out, "        serial %s at %d baud\n", c->hdlc_device,
                        c->hdlc_baud ? c->hdlc_baud : HDLC_SERIAL_DEFAULT_BAUD);
            }
            else if (c->hdlc_is_server)
            {
                fprintf(out, "        server port %d\n", c->hdlc_port);
            }
            else
            {
                fprintf(out, "        client %s:%d\n", c->hdlc_host, c->hdlc_port);
            }
        }
    }

    fprintf(out, "  Terminals: console(0)");
    for (int i = 0; i < cfg->terminalCount; i++)
    {
        fprintf(out, ", %d", cfg->terminals[i]);
    }
    fprintf(out, " at %g baud\n", cfg->terminalBaud);

    fprintf(out, "  Peripherals: papertape-reader=%s papertape-punch=%s lineprinter=%s\n",
            cfg->ptreader_enabled ? "on" : "off", cfg->ptpunch_enabled ? "on" : "off",
            cfg->lineprinter_enabled ? "on" : "off");

    if (cfg->boot.is_disc)
    {
        fprintf(out, "  Boot: %s.%d.%d\n", mc_ctrl_type_name(cfg->boot.type), cfg->boot.wheel,
                cfg->boot.unit);
    }
    else if (cfg->boot.file_boot_type == BOOT_CDC)
    {
        fprintf(out, "  Boot: cdc (cartridge disc LOAD)\n");
    }
    else if (cfg->boot.file_boot_type == BOOT_NONE)
    {
        fprintf(out, "  Boot: none\n");
    }
    else
    {
        fprintf(out, "  Boot: %s:%s\n", cfg->boot.file_boot_type == BOOT_BPUN ? "bpun" : "aout",
                cfg->boot.file);
    }
    if (cfg->nd500.enabled)
    {
        fprintf(out, "  ND-500     : %d MB", cfg->nd500.memory_mb ? cfg->nd500.memory_mb : 16);
        if (cfg->nd500.kernel[0])
        {
            fprintf(out, ", kernel %s", cfg->nd500.kernel);
        }
        else
        {
            fprintf(out, ", kernel from the root disc");
        }
        fprintf(out, "\n");
        for (int i = 0; i < MC_ND500_MAX_DISKS; i++)
        {
            if (!cfg->nd500.disks[i][0])
            {
                continue;
            }
            fprintf(out, "               disk%d %s (%s)\n", i, cfg->nd500.disks[i],
                    cfg->nd500.disk_writable[i] ? "read-write" : "read-only");
        }
    }
}

/* ------------------------------------------------------------------ */
/* INI serializer (--write-config / web Download-.ini)                 */
/* ------------------------------------------------------------------ */
bool mc_write_file(const MachineConfig *cfg, const char *path, char *err, size_t errlen)
{
    if (!cfg || !path)
    {
        return false;
    }
    FILE *f = fopen(path, "w");
    if (!f)
    {
        return mc_err(err, errlen, path, 0, "cannot write config file (%s).", strerror(errno));
    }

    fprintf(f, "# nd100x machine configuration (generated)\n");
    fprintf(f, "# Toggle a device with 'enabled = yes|no'. Sections are [type.thumbwheel].\n\n");

    fprintf(f, "[machine]\n");
    /* Write the plain family number when the model IS what that number has
     * always meant, so existing files round-trip unchanged; write the model
     * name only when the number could not express it. */
    {
        int plain;
        if (mc_cpu_type_for_number(cfg->cpu_type, &plain) && plain == cfg->cpu_model)
        {
            fprintf(f, "cpu = %d\n", cfg->cpu_type);
        }
        else
        {
            fprintf(f, "cpu = %s\n", cpumodel_name((CpuType)cfg->cpu_model));
        }
    }
    fprintf(f, "fpp = %d\n", cfg->fpp_bits);
    fprintf(f, "rtc = %s\n", cfg->rtc_wall ? "wall" : "ticks");
    fprintf(f, "mms = %d\n\n", cfg->mms);

    for (int i = 0; i < cfg->controllerCount; i++)
    {
        const McController *c = &cfg->controllers[i];
        const ControllerDescriptor *d = mc_descriptor_for_type(c->type);
        if (!d)
        {
            continue;
        }
        fprintf(f, "[controller.%s.%d]\n", d->name, c->wheel);
        fprintf(f, "enabled = %s\n", c->enabled ? "yes" : "no");
        if (d->is_disc)
        {
            for (int s = 0; s < d->disk_slots; s++)
            {
                if (!c->disks[s].present)
                {
                    continue;
                }
                if (c->type == CTRL_SCSI)
                {
                    fprintf(f, "disk%d = %s:%s\n", s, scsi_unit_type_name(c->disks[s].media),
                            c->disks[s].image);
                }
                else
                {
                    fprintf(f, "disk%d = %s\n", s, c->disks[s].image);
                }
            }
        }
        else if (c->type == CTRL_HDLC)
        {
            if (c->hdlc_is_serial)
            {
                fprintf(f, "mode = serial\n");
                fprintf(f, "device = %s\n", c->hdlc_device);
                fprintf(f, "baud = %d\n", c->hdlc_baud ? c->hdlc_baud : HDLC_SERIAL_DEFAULT_BAUD);
            }
            else
            {
                fprintf(f, "mode = %s\n", c->hdlc_is_server ? "server" : "client");
                if (!c->hdlc_is_server && c->hdlc_host[0])
                {
                    fprintf(f, "host = %s\n", c->hdlc_host);
                }
                fprintf(f, "port = %d\n", c->hdlc_port);
            }
        }
        else if (c->type == CTRL_ETHERNET)
        {
            if (c->eth_net[0])
            {
                fprintf(f, "net = %s\n", c->eth_net);
            }
            if (c->eth_bank != 0)
            {
                fprintf(f, "bank = %d\n", c->eth_bank);
            }
            if (c->eth_trace[0])
            {
                fprintf(f, "trace = %s\n", c->eth_trace);
            }
        }
        fprintf(f, "\n");
    }

    fprintf(f, "[terminals]\n");
    fprintf(f, "enabled = ");
    for (int i = 0; i < cfg->terminalCount; i++)
    {
        fprintf(f, "%s%d", i ? ", " : "", cfg->terminals[i]);
    }
    fprintf(f, "\nbaud = %g\n\n", cfg->terminalBaud);

    fprintf(f, "[peripheral.papertape-reader]\nenabled = %s\n\n",
            cfg->ptreader_enabled ? "yes" : "no");
    fprintf(f, "[peripheral.papertape-punch]\nenabled = %s\n\n",
            cfg->ptpunch_enabled ? "yes" : "no");
    fprintf(f, "[peripheral.lineprinter]\nenabled = %s\n\n",
            cfg->lineprinter_enabled ? "yes" : "no");

    fprintf(f, "[boot]\n");
    if (cfg->boot.is_disc)
    {
        fprintf(f, "device = %s.%d.%d\n\n", mc_ctrl_type_name(cfg->boot.type), cfg->boot.wheel,
                cfg->boot.unit);
    }
    else if (cfg->boot.file_boot_type == BOOT_CDC)
    {
        fprintf(f, "device = cdc\n\n");
    }
    else if (cfg->boot.file_boot_type == BOOT_NONE)
    {
        fprintf(f, "device = none\n\n");
    }
    else
    {
        fprintf(f, "device = %s:%s\n\n", cfg->boot.file_boot_type == BOOT_BPUN ? "bpun" : "aout",
                cfg->boot.file);
    }

    fprintf(f, "[runtime]\n");
    if (cfg->runtime.telnet_port)
    {
        fprintf(f, "telnet = %d\n", cfg->runtime.telnet_port);
    }
    if (cfg->runtime.telnet_console)
    {
        fprintf(f, "telnet_console = on\n");
    }
    if (cfg->runtime.throttle_mhz)
    {
        fprintf(f, "throttle = %g\n", cfg->runtime.throttle_mhz);
    }
    if (cfg->runtime.host_cpu_full >= 0)
    {
        fprintf(f, "host_cpu = %s\n", cfg->runtime.host_cpu_full ? "full" : "low");
    }
    if (cfg->runtime.idle_count >= 0)
    {
        fprintf(f, "idle_count = %d\n", cfg->runtime.idle_count);
    }
    if (cfg->runtime.charset[0])
    {
        fprintf(f, "charset = %s\n", cfg->runtime.charset);
    }
    if (cfg->runtime.console_lf >= 0)
    {
        fprintf(f, "console_lf = %s\n", cfg->runtime.console_lf ? "lf" : "cr");
    }
    if (cfg->runtime.printdir[0])
    {
        fprintf(f, "printdir = %s\n", cfg->runtime.printdir);
    }
    if (cfg->runtime.tapedir[0])
    {
        fprintf(f, "tapedir = %s\n", cfg->runtime.tapedir);
    }
    if (cfg->runtime.debugger_port)
    {
        fprintf(f, "debugger = %d\n", cfg->runtime.debugger_port);
    }
    if (cfg->runtime.trace)
    {
        fprintf(f, "trace = on\n");
    }
    if (cfg->runtime.verbose)
    {
        fprintf(f, "verbose = on\n");
    }
    if (!cfg->runtime.boot_status)
    {
        fprintf(f, "boot_status = off\n");
    }
    if (cfg->runtime.log_spec[0])
    {
        fprintf(f, "log = %s\n", cfg->runtime.log_spec);
    }
    if (cfg->runtime.trace_nd110[0])
    {
        fprintf(f, "trace_nd110 = %s\n", cfg->runtime.trace_nd110);
    }
    if (cfg->runtime.mon_log[0])
    {
        fprintf(f, "mon_log = %s\n", cfg->runtime.mon_log);
    }
    if (cfg->runtime.trace_float[0])
    {
        fprintf(f, "trace_float = %s\n", cfg->runtime.trace_float);
    }
    if (cfg->runtime.ring_at_pf)
    {
        fprintf(f, "ring_at_pf = %ld\n", cfg->runtime.ring_at_pf);
    }
    if (cfg->runtime.ring_at_clpt)
    {
        fprintf(f, "ring_at_clpt = %ld\n", cfg->runtime.ring_at_clpt);
    }
    if (cfg->runtime.record_code[0])
    {
        fprintf(f, "record_code = %s\n", cfg->runtime.record_code);
    }
    if (cfg->runtime.record_writes[0])
    {
        fprintf(f, "record_writes = %s\n", cfg->runtime.record_writes);
    }
    if (cfg->runtime.drum[0])
    {
        fprintf(f, "drum = %s\n", cfg->runtime.drum);
    }
    if (cfg->runtime.cdc[0])
    {
        fprintf(f, "cdc = %s\n", cfg->runtime.cdc);
    }
    if (cfg->runtime.memory_mb)
    {
        fprintf(f, "memory = %d\n", cfg->runtime.memory_mb);
    }
    if (cfg->runtime.shell_enabled)
    {
        fprintf(f, "shell = on\n");
    }
    if (cfg->runtime.nd100_root[0])
    {
        fprintf(f, "nd100_root = %s\n", cfg->runtime.nd100_root);
    }
    if (cfg->runtime.script[0])
    {
        fprintf(f, "script = %s\n", cfg->runtime.script);
    }

    /* The ND-500, when there is one. Written LAST because it describes a whole
     * second machine and reads better after the ND-100 is fully described.
     *
     * Only written when enabled: a machine with no ND-500 should produce a file
     * that does not mention one, or every .ini in the project grows a section
     * about hardware it does not have. */
    if (cfg->nd500.enabled)
    {
        fprintf(f, "\n[nd500]\n");
        if (cfg->nd500.memory_mb)
        {
            fprintf(f, "memory = %d\n", cfg->nd500.memory_mb);
        }
        if (cfg->nd500.kernel[0])
        {
            fprintf(f, "kernel = %s\n", cfg->nd500.kernel);
        }
        if (cfg->nd500.pseg[0])
        {
            fprintf(f, "pseg = %s\n", cfg->nd500.pseg);
        }
        if (cfg->nd500.dseg[0])
        {
            fprintf(f, "dseg = %s\n", cfg->nd500.dseg);
        }
        for (int i = 0; i < MC_ND500_MAX_DISKS; i++)
        {
            if (!cfg->nd500.disks[i][0])
            {
                continue;
            }
            /* The prefix is always written, never left implicit. Read-only is
             * the default here and rw: is the unusual, damaging one - a reader
             * should not have to remember which way round it is. */
            fprintf(f, "disk%d = %s:%s\n", i, cfg->nd500.disk_writable[i] ? "rw" : "ro",
                    cfg->nd500.disks[i]);
        }
    }

    /* The MFbus pool. ONE for the whole machine - every ND-5000 runs out of it
     * and the ND-100 sees it as MPM5 memory. */
    if (cfg->mfbus.enabled)
    {
        fprintf(f, "\n[mfbus]\n");
        if (cfg->mfbus.size_mb)
        {
            fprintf(f, "size = %d\n", cfg->mfbus.size_mb);
        }
        if (cfg->mfbus.base_page_set)
        {
            /* Written OCTAL with the trailing B, because that is how every
             * manual and every MEM-CONF listing writes a page number, and a
             * round trip through this file must not silently change the base. */
            fprintf(f, "base_page = %06oB\n", (unsigned)cfg->mfbus.base_page);
        }
        for (int i = 0; i < cfg->mfbus.partCount; i++)
        {
            const McMfbusPart *part = &cfg->mfbus.parts[i];
            if (part->pages == 0)
            {
                continue;
            }
            fprintf(f, "\n[mfbus.part.%d]\n", i);
            fprintf(f, "pages = %d\n", part->pages);
            fprintf(f, "nd100 = %s\n", part->nd100 ? "yes" : "no");
            fprintf(f, "nd500_p = %s\n", part->nd500_p ? "yes" : "no");
            fprintf(f, "nd500_d = %s\n", part->nd500_d ? "yes" : "no");
        }
    }

    if (cfg->octobus.enabled)
    {
        fprintf(f, "\n[controller.octobus.0]\nenabled = yes\n");
    }

    for (int c = 0; c < cfg->nd5000Count; c++)
    {
        const McNd5000 *cpu5 = &cfg->nd5000[c];
        fprintf(f, "\n[nd5000.%d]\n", cpu5->slot);
        fprintf(f, "enabled = %s\n", cpu5->enabled ? "yes" : "no");
        /* Octal with the trailing B: 070B is 56, and 70 decimal would not even
         * fit the 6-bit station field. */
        fprintf(f, "station = %03oB\n", (unsigned)cpu5->station);
        if (cpu5->base_page_set)
        {
            fprintf(f, "base_page = %06oB\n", (unsigned)cpu5->base_page);
        }
        fprintf(f, "cpu_type = %d\n", cpu5->cpu_type ? cpu5->cpu_type : 5000);
        if (cpu5->kernel[0])
        {
            fprintf(f, "kernel = %s\n", cpu5->kernel);
        }
        if (cpu5->pseg[0])
        {
            fprintf(f, "pseg = %s\n", cpu5->pseg);
        }
        if (cpu5->dseg[0])
        {
            fprintf(f, "dseg = %s\n", cpu5->dseg);
        }
        for (int i = 0; i < MC_ND500_MAX_DISKS; i++)
        {
            if (!cpu5->disks[i][0])
            {
                continue;
            }
            fprintf(f, "disk%d = %s:%s\n", i, cpu5->disk_writable[i] ? "rw" : "ro",
                    cpu5->disks[i]);
        }
    }

    /* Sticky error flag: one test covers every fprintf above, and fclose
     * reports the final flush. Either failure leaves a half-written config
     * file that would load again with sections silently missing. */
    bool lost = (ferror(f) != 0);
    if (fclose(f) != 0)
    {
        lost = true;
    }
    if (lost)
    {
        return mc_err(err, errlen, path, 0, "config file was not written completely (%s).",
                      strerror(errno));
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* CPU number -> CpuType                                               */
/* ------------------------------------------------------------------ */
bool mc_cpu_type_for_number(int cpu_number, int *out_type)
{
    switch (cpu_number)
    {
    case 100:
        if (out_type)
        {
            *out_type = ND100;
        }
        return true;
    case 110:
        if (out_type)
        {
            *out_type = ND110;
        }
        return true;
    case 120:
        if (out_type)
        {
            *out_type = ND120CX;
        }
        return true;
    default:
        return false;
    }
}
