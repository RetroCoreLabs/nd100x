/*
 * machine_setup.c - set up the ND-100 machine (machine_setup.h; was src/ndmon/nd100_run_machine.c).
 *
 * The part of nd100x's initialize() that comes before and around machine_init: the CPU
 * model, the memory size, the paging system, the FPP width and the RTC time base, then
 * machine_init. The nd100x front end (every mode, the shell included), the browser (WASM)
 * build and sintranx all call it, so a machine is set up one way. In the machine library, apart
 * from nd100_run.c, because the shell unit test compiles nd100_run.c with no machine library.
 * See docs/RUN-PROGRAM-LIBRARY.md.
 */

#include "machine_setup.h"

#include <stdio.h>
#include <string.h>

#include "cpu_types.h"
#include "cpu_protos.h"
#include "machine_types.h"
#include "machine_protos.h"
#include "devices_protos.h" /* rtc_set_wall_clock_mode */
/* ---- The machine a program runs on ------------------------------------------------------- */

void nd100_run_machine_defaults(Nd100MachineSettings *s)
{
    memset(s, 0, sizeof *s);
    s->cpu_type = ND100CX; /* the model VERSN reports and TPE/CONFIGURATION prints */
    s->memory_mb = 4;      /* 2097152 words */
    s->mms_type = 2;       /* MMS2: SINTRAN and every existing machine */
    s->fpp_bits = 48;
    s->rtc_wall = true;
    s->debugger_enabled = false;
    s->debugger_port = 4711;
}

int nd100_run_machine_start(const Nd100MachineSettings *s, char *why, size_t whyn)
{
    if (s->memory_mb < 1 || s->memory_mb > 16)
    {
        snprintf(why, whyn, "memory %d MB: 1 to 16 MB", s->memory_mb);
        return -1;
    }
    if (s->mms_type != 1 && s->mms_type != 2)
    {
        snprintf(why, whyn, "paging system %d: 1 (MMS1) or 2 (MMS2)", s->mms_type);
        return -1;
    }
    if (s->fpp_bits != 32 && s->fpp_bits != 48)
    {
        snprintf(why, whyn, "FPP width %d: 32 or 48", s->fpp_bits);
        return -1;
    }

#ifdef ND100X_CPU_LOCAL
    if (s->debugger_enabled)
    {
        snprintf(why, whyn, "with ND100X_CPU_LOCAL the debugger is started with debugger_serve() (debugger.h)");
        return -1;
    }
    if (cpu_count() != 0)
    {
        snprintf(why, whyn, "there are ND-100 CPUs already; the settings are for CPUs made after them");
        return -1;
    }
#endif

    /* The paging system BEFORE machine_init -> cpu_init -> CreatePagingTables(), which sizes
     * the shadow memory from it (MMS1 4 page tables, MMS2 16). */
    g_mms_type = (s->mms_type == 1) ? MMS1 : MMS2;

    /* The memory size BEFORE cpu_init, which sizes the ECC latch and the MMS shadow from it.
     * Bounded by the physical backing array. */
    g_nd_memsize = (uint32_t)s->memory_mb * ND_WORDS_PER_MB;
    if (g_nd_memsize > ND_MEMSIZE_MAX_WORDS)
    {
        g_nd_memsize = ND_MEMSIZE_MAX_WORDS;
    }

    /* The CPU model BEFORE cpu_init: Setup_Instructions() reads it to decide which opcode
     * groups exist. The FPP width is a separate factory option. */
    g_current_cpu_type = s->cpu_type;
    g_current_fpp_type = (s->fpp_bits == 32) ? FPP32 : FPP48;

#ifndef ND100X_CPU_LOCAL
    rtc_set_wall_clock_mode(s->rtc_wall);
#endif

    if (s->before_init)
    {
        s->before_init(s->before_init_context);
    }

#ifdef ND100X_CPU_LOCAL
    cpu_init_shared();
    return 0;
#else
    if (machine_init(s->debugger_enabled, s->debugger_port) != 0)
    {
        snprintf(why, whyn, "the machine could not be set up (out of memory, or the device "
                            "manager)");
        return -1;
    }
    return 0;
#endif
}

void nd100_run_machine_stop(void)
{
#ifndef ND100X_CPU_LOCAL
    machine_cleanup();
#endif
}
