/*
 * machine_setup.h - set up the ND-100 machine: the CPU model, the memory size, the paging system,
 * the FPP width and the RTC time base, then machine_init. The one way a machine is set up in
 * nd100x: the front end (every mode, the shell included), the browser (WASM) build and sintranx
 * all call it (nd-lang docs/ndmon-to-ndmonlib-2026-12-19.md step H). Was src/ndmon/nd100_run_machine.c.
 */
#ifndef ND100X_MACHINE_SETUP_H
#define ND100X_MACHINE_SETUP_H

#include <stdbool.h>
#include <stddef.h>

#include "cpu_types.h"

/* What the machine is set up with before machine_init(). nd100x has one machine per process
 * (the devices, and the settings below for every CPU), so these are copied into globals; nothing
 * else is kept. With ND100X_CPU_LOCAL there are no devices: the settings are for the CPUs made after
 * it with cpu_new(), rtc_wall has no meaning and debugger_enabled is refused. */
typedef struct Nd100MachineSettings {
    CpuType cpu_type;       /* the CPU model; it decides which opcodes exist (VERSN, ND-110) */
    int memory_mb;          /* installed main memory, 1..16 MB */
    int mms_type;           /* paging system: 1 = MMS1 (4 page tables), 2 = MMS2 (16) */
    int fpp_bits;           /* floating point width: 48 (standard) or 32 (the option) */
    bool rtc_wall;          /* RTC time base: true = wall clock 20 ms, false = instruction ticks */
    bool debugger_enabled;  /* the DAP debugger thread */
    int debugger_port;
    /* Optional: called after the fields above are in force and before machine_init(), for a
     * caller that changes the CPU half of the machine itself (nd100x applies the [machine]
     * section of its .ini here, mc_apply_cpu). NULL: nothing. */
    void (*before_init)(void *context);
    void *before_init_context;
} Nd100MachineSettings;

/* The settings `nd100x --shell` uses with no .ini and no options: ND-100/CX, 4 MB, MMS2,
 * 48-bit FPP, wall-clock RTC, no debugger (port 4711), no hook. */
void nd100_run_machine_defaults(Nd100MachineSettings *s);

/* Put the settings in force and set the machine up (machine_init: drive tables, CPU, devices).
 * Returns 0, or -1 with why[] set: a setting out of range (nothing changed), or the machine
 * could not be set up. With ND100X_CPU_LOCAL: on one thread, before the others make CPUs, and refused
 * while there are any. */
int nd100_run_machine_start(const Nd100MachineSettings *s, char *why, size_t whyn);

/* Take the machine down again (machine_cleanup). With ND100X_CPU_LOCAL nothing: free the CPUs. */
void nd100_run_machine_stop(void);

#endif /* ND100X_MACHINE_SETUP_H */
