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

## Not done yet

- Inside nd100x, nd500x is still built with `ND500X_WITH_NDMON=OFF` (its `nd500_mon` and
  `nd500_run` libraries are not built there). sintranx using nd100x's copy of nd500x for the
  :DOM run needs that switched on when a `mon` target exists; not changed in this round.
- Several programs at once in one process (sintranx phase 1 step 8).
