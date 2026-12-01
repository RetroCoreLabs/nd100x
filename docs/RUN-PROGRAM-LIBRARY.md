# Running one program as a library call, and the MON handler with a context

Asked by the sintranx session (sintranx `src/docs/emulator-run-program-request.md`, 2026-12-01).
The ND-500 side is nd500x `docs/RUN-PROGRAM-LIBRARY.md`.

## What changes

1. **The MON handler with a context.** Next to `cpu_set_mon_handler(CpuMonHandler)`, which is
   kept, `cpu_set_mon_handler_ctx(CpuMonHandlerCtx, void *context)` and
   `cpu_get_mon_handler_ctx(void **context)`, where
   `typedef void (*CpuMonHandlerCtx)(void *context, uint16_t mon_number)`. When set it is used
   first. It runs inside the MON instruction on the thread that runs the CPU and may block.
   nd100x has one CPU per process (the registers are globals), so there is no CPU argument;
   state that belongs to one program goes behind the context pointer, not into new globals.

2. **The glue is a library: `nd100_mon`** (`src/ndmon/nd100x_ndmon.c`, moved from the front
   end). Its handler `nd100_mon_glue_call(void *context, uint16_t mon)` takes an
   `Nd100MonGlue*` (the `MonSession*` the call is for, NULL for the console session, and
   whether the stop notice is collected into `stop_text` instead of going to stderr). The
   shell's own functions (`nd100x_ndmon_enable` and the rest) are unchanged.

3. **The run call: library `nd100_run`** (`src/ndmon/nd100_run.c`):
   `nd100_run_load` (the shell's RUN-PROGRAM loader, moved: :PROG and :BPUN, messages in
   `why[]`), `nd100_run_execute` (the machine loop until the CPU stops, with the host's work
   between slices as a `tick` callback, a stop flag, the session, the handler), and
   `nd100_run_program` (both). The shell loads and runs through them; the machine loop body of
   `nd100x.c` became `host_tick`, used by the normal loop and as the shell's tick.

4. **One ndmonlib.** When the parent build already has a `mon` target (sintranx), nd100x uses
   it and does not add `external/ndmonlib`.

5. **nd500x inside nd100x has its MON libraries.** ndmonlib (the parent's `mon` target or
   nd100x's own `external/ndmonlib`) is added before nd500x, and nd500x is built with
   `ND500X_WITH_NDMON` equal to nd100x's own choice, so `nd500_mon` and `nd500_run` exist in
   an nd100x build and use the same ndmonlib. Without ndmonlib (the Windows and RISC-V release
   builds, WASM) it stays OFF, as before. nd500x's own tests are not built inside nd100x.

6. **nd100x as a subproject.** Every nd100x CMake file names its own tree with
   `ND100X_SOURCE_DIR` / `ND100X_BINARY_DIR`, never `CMAKE_SOURCE_DIR` / `CMAKE_BINARY_DIR`
   (those are the parent's tree when sintranx adds nd100x). `cjson_objects` is made only when no
   target of that name exists. `ND100X_LIBRARIES_ONLY` (ON by default when nd100x is not the
   top-level project) builds no front end and no tests.

7. **The machine set-up is a library call too** (`src/ndmon/nd100_run_machine.c`, in
   `nd100_run`): `nd100_run_machine_defaults` fills an `Nd100MachineSettings` with what
   `nd100x --shell` uses with no .ini and no options (ND-100/CX, 4 MB, MMS2, 48-bit FPP,
   wall-clock RTC, no debugger); `nd100_run_machine_start` puts the settings in force, runs an
   optional `before_init` hook and then `machine_init`; `nd100_run_machine_stop` is
   `machine_cleanup`. nd100x's own `initialize()` (every mode, the shell included) sets the
   machine up through it; the front end's .ini `[machine]` section and the verbose banner are
   its hook. No new process-wide state: the settings are copied into the globals the machine
   already has (one machine per process).

## Not done yet

- Several programs at once in one process (sintranx phase 1 step 8).
