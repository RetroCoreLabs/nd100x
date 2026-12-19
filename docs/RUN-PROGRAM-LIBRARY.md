# Running one program as a library call, and the MON handler with a context

Asked by the sintranx session (sintranx `src/docs/emulator-run-program-request.md`, 2026-12-01).
The ND-500 side is nd500x `docs/RUN-PROGRAM-LIBRARY.md`.

## What changes

1. **The MON handler with a context.** Next to `cpu_set_mon_handler(CpuMonHandler)`, which is
   kept, `cpu_set_mon_handler_ctx(CpuMonHandlerCtx, void *context)` and
   `cpu_get_mon_handler_ctx(void **context)`, where
   `typedef void (*CpuMonHandlerCtx)(void *context, uint16_t mon_number)`. When set it is used
   first. It runs inside the MON instruction on the thread that runs the CPU and may block.
   The CPU is the one the calling thread works with (item 13); state that belongs to one program
   goes behind the context pointer, not into new globals.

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

7. **The machine set-up is a library call too** (`src/machine/machine_setup.c`, in the
   `machine` library, declared in `machine_setup.h`; the browser build uses it as well): `nd100_run_machine_defaults` fills an `Nd100MachineSettings` with what
   `nd100x --shell` uses with no .ini and no options (ND-100/CX, 4 MB, MMS2, 48-bit FPP,
   wall-clock RTC, no debugger); `nd100_run_machine_start` puts the settings in force, runs an
   optional `before_init` hook and then `machine_init`; `nd100_run_machine_stop` is
   `machine_cleanup`. nd100x's own `initialize()` (every mode, the shell included) sets the
   machine up through it; the front end's .ini `[machine]` section and the verbose banner are
   its hook. No new process-wide state: the settings are copied into the globals the machine
   already has (one machine per process).

8. **The input wait is on the program's thread** (2026-12-02, sintranx S6; the same as nd500x).
   The calls that wait for input from an ND-100 program (1B, 21B, 50B, 310B) are not committed
   (`wait_requested`). `nd100_mon_glue_call` then sets P back to the MON, notes the wait of the
   session's console in the glue (`Nd100MonGlue.wait`, from ndmonlib's `mon_console_wait_begin`)
   and returns. `nd100_run_execute` has a handler of its own around the host's: after the host's
   handler has returned, it makes the wait on the thread that runs the program, with the CPU in
   the MON instruction. Then: `stop_flag` set, the run is ABORTED; the wait gave 0, it stops by
   name ("the input has ended"); else the MON is made again and takes the byte. Other sessions'
   calls go through meanwhile. nd100x needs no `mon_enter` for it: the run library makes no
   ndmonlib call of its own at a wait, the noting is inside the handler.

   What the host must do: give `mon_glue` with `mon_handler` (without it a wait is tried again
   between slices); the console's wait functions may be called on the program's thread while its
   other functions are called on the host's MON thread; to end a run, set `stop_flag` and make the
   console's wait return. No field was added to the request. The shell's own console has no wait
   function and is tried again between slices as before.

9. **A call's own wait (ndmonlib `mon_wait.h`, 2026-12-02).** A call may wait for something other
   than typed input (a window's event, a message). Its handler calls `mon_request_wait` with a
   `MonCallWait` and returns; the glue notes it (`Nd100MonGlue.call_wait`) and puts P back to the call, and `nd100_run_execute` calls
   `wait` on the program's thread, with nothing held, then makes the call again. The second
   entry sees `wait_retry` 1, `wait_result` (woken or the time limit passed) and `wait_left_ms`; it
   may ask to wait again with that. The mark is for that call at that address only. The console's wait
   is not touched, and typed bytes do not end a call's own wait.

   What the host must do so that no wake is lost: keep a counter that every event and every stop
   changes, under a lock; read it in the same look, under that lock, that finds no event, and give
   it as `ticket`; `wait` returns at once when the counter is not the ticket. To stop a run, set
   `stop_flag` FIRST and change the counter after it (the other way round the program may see the
   change, find no flag and no event, and wait again for a change that has already been made).
   Give `mon_glue` with `mon_handler`; without it, or outside the run library, a call that asks for
   its own wait stops the program by name. A `wait` that answers `MON_WAIT_ABORTED` ends the run
   ABORTED too.

10. **A privileged or an illegal instruction ends the run** (`ND100_RUN_FAULT`): no operating system
   is there to take the level 14 interrupt. An illegal one ends with the line SINTRAN III prints,
   `ERROR 24 AT      5; ILLEGAL INSTRUCTION` (the address after the instruction; lane 2, 2026-12-02).
   Illegal is every word the CPU has no instruction for, as for the interrupt itself; the ND-100
   Reference Manual (ND-06.014.2A, 3.3.9) names 1402XX, 1405XX, 1407XX, 1411XX, 1413XX, 1415XX,
   1417XX, 1421XX, 1423XX and 1425XX when they are not implemented. In a booted SINTRAN nothing
   changes. A page fault, a protect violation and memory out of range end the run too, as
   `[STOP] page fault at P=001000B, address 150000B`, unless the program has the interrupt system on and takes
   that level 14 interrupt itself. The shell gives a :PROG every page, so an ordinary program gives none of them;
   what SINTRAN III prints is not measured. Before, such a program repeated its instruction for ever.
11. **The endings have names of their own.** `ND100_RUN_FAULT` (item 10, item 14),
   `ND100_RUN_INPUT_ENDED` (the program waits for input and none can come) and `ND100_RUN_WATCHPOINT`
   (`--watch`) were all `ND100_RUN_MON_STOP` before; that one is now only a monitor call that
   stopped the program. The text is as before. `ND100_RUN_USER_BREAK` is ESCAPE while the program
   waited in 1B, 310B or 503B (ndmonlib `MonContext.user_break`): no dump, and `Nd100RunResult.at` is
   the address of that MON, which SINTRAN III prints as `USER BREAK AT` and the address right-aligned in
   8 characters, then `B` (nd-lang `docs/measurements/terminal-settings-program-end-2026-12-07.md`).
   When the program has set an escape handler with 300B, ESCAPE in 1B or 267B is no user break: the
   call is not committed and the program goes on at the handler with A 4, T 4214B, X the handler's
   address, L 177777B, D and B as they were (ndmonlib `MonContext.escape_to_handler`, BUGS.md M84;
   nd-lang `docs/measurements/user-escape-nd100-2026-12-07.md`).
   Every end then puts the terminal's echo (3B) and break (4B) strategies back, in a `mon_enter`
   step of its own (ndmonlib `mon_terminal_program_end`, BUGS.md M82): measured for 0B and ESCAPE;
   whether SINTRAN III does it at the end or at the next command line is not measured.
12. **A dump of an ended program.** `ND100_RUN_FAULT`, `ND100_RUN_MON_STOP` and a stop flag of
   `ND100_RUN_STOP_DUMP` leave `NAME-001:DUMP` in the user's SINTRAN folder; no other ending does, and
   neither does a run with a host handler whose `mon_glue` was not given. The file, its form and what is
   kept: ndmonlib `docs/dump-files.md`. `Nd100RunResult.dump` says how it went: `name`, or `why` (for example
   that the session's user is not in `USERS.JSON`), or both empty. `end` and `text` do not change with it.
   `src/ndmon/nd100_dump.c` reads the CPU on the thread that ran it; the session's part and the
   writing are steps made through `Nd100RunRequest.mon_enter` (as `Nd500RunRequest` has it): one to
   begin, one for each 256 KB, one to end.
   `MEM`: pages of 2,048 bytes (1,024 words, high byte first); the space is the page table, `0`..`3` or
   `0`..`F`; `R` is the first 64K words of physical memory when paging is off. `MAP`, version 2: 8 bytes an
   entry, high byte first: a letter, a number, 2 bytes, 4 bytes: `F`, the first, the paging system (1 or 2;
   whether paging is on is in `STS`, bit 14), `C` the paging control register of a level,
   `T` a page table entry that is not 0 (table, page, the 32-bit entry). Version 1 had no `F`; it is refused by name. `LAST` is there only
   when the instruction ring is on. The call chain is the stop itself only: an ND-100 program has no
   one form of a chain.
   `nd100x --dump FILE --dap PORT` opens it in the debugger (`nd100_dump_load.h`, `debugger_add_dump` in `debugger.h`;
   `docs/HOWTO_DEBUGGING.md` section 5).
13. **Several programs at a time (`ND100X_CPU_LOCAL`).** What one ND-100 CPU has is in one struct,
   `Nd100Cpu` (`cpu_types.h`). Without the CMake option there is one, `g_nd100_cpu`, named directly: nd100x
   and the WebAssembly build. With `-DND100X_CPU_LOCAL=ON` (the libraries only, or CMake
   refuses it) a host makes as many as it wants, and each thread names its own.

   | Call | What it does |
   |---|---|
   | `nd100_run_machine_start` | once, on one thread, before the CPUs: the settings and the dispatch table. Refused by name while there are CPUs, and with `debugger_enabled` (the debugger is started with `debugger_serve`) |
   | `cpu_new(why, size)`, `cpu_free(cpu)` | a CPU with its own memory (the installed size), page tables and registers. Free it when no thread works with it. Without the option: the one CPU, once at a time |
   | `cpu_bind(cpu)` | the calling thread works with it; gives the one before. `cpu_bind(NULL)`: with none |
   | `nd100_run_load` | loads into the CPU the thread works with; with none it fails by name |
   | `Nd100RunRequest.cpu` | `nd100_run_execute` and `nd100_run_program` bind it, and the one before at the end |
   | `Nd100MonGlue.cpu` | set by `nd100_run_execute`; `nd100_mon_glue_call` binds it for the length of a call, so a call may be made on the host's MON thread |

   Host code that reads a program's memory or registers outside a monitor call binds its CPU first. ndmonlib is
   not for several threads: give `mon_handler` and `mon_enter`, and make every ndmonlib call on one
   thread, the sessions' too.

   **A debugger on one of them** (`debugger.h`, the library `debugger`): `debugger_serve(port)` once,
   `debugger_add_program(cpu, number, name)` after the load, `debugger_remove_program(cpu, exit_code)` after the run and
   before `cpu_free`. The client names a program by its number in the attach argument `programContext`; without one
   it gets the one it is on, or the only one there is. Breakpoints, watchpoints, steps and the trace are for that CPU only;
   the others run on. An attach to another program takes them back, and the one that was left stays stopped when it
   was. A program that waits in a monitor call can be paused and read at once; it stands when the wait is over.

   Such a CPU has no devices: `IOX` is a privileged instruction, which ends the program, and the device tick
   is not made. The run library's programs run on level 0 with the interrupt system off, so no clock pulse
   could reach one. Process-wide, set before the CPUs: CPU model, FPP, paging system, memory size,
   `--idle`, the throttle; and the debugging aids (instruction ring, `ND100X_GUEST_MON_DUMP`), which do not
   tell the CPUs apart.
14. **A fault in a monitor call** (a parameter in a page the program does not have) is noted and not
   trapped: the call runs host code, on a thread of its own in some hosts. The call goes on with 0 for what it
   read; then the program is ended by name (`MON 3B: the call read address 150000B, ...`),
   `ND100_RUN_FAULT` and `Nd100MonGlue.fault`, with no register given back. Before, the trap
   left the call by a jump, out of another thread's stack when the call was made on one. What SINTRAN III
   prints for it was not measured.

Tests: `run_end_tests` (a fault in a call, both forms of handler; memory zero at a load), `run_many`
(`tests/run_many`: two programs at a time, faults, a stop, 100 starts and stops; with the sanitizer of the
build). Speed: `tools/speed-compare.sh`.
