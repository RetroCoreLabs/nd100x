# DAP capabilities of the nd100x debugger

What the nd100x DAP server offers a debugger client. How to use it is in
`docs/DAP_INTEGRATION_GUIDE.md`.

## What the server says it supports

`src/debugger/debugger.c`, the `dap_server_set_capabilities()` call. "Live only" means the
capability is offered while a live program is attached and not when only a dump is served:

| Capability | Offered |
|---|---|
| configurationDone, terminate, terminateDebuggee, valueFormattingOptions (VS Code "View as hex"), readMemory, disassemble, evaluateForHovers | always |
| restart, writeMemory, logPoints, steppingGranularity, instructionBreakpoints, dataBreakpoints (memory watchpoints), setVariable, conditionalBreakpoints, hitConditionalBreakpoints, functionBreakpoints | live only |

What some of them do, and where they end:

- **Hit condition:** `N` or `== N` stops the Nth time the breakpoint is reached with its condition true;
  `>= N`, `> N`, `<= N`, `< N`, and `% N` for every Nth time. A condition or hit condition that cannot be
  read is answered `verified: false` with the reason. A memory watch takes neither.
- **Log points:** at most 100 lines a second are shown; one line tells how many were left out.
- **Launch:** the program starts at `configurationDone` (or `continue`). An attach leaves a running
  machine running.
- **Restart:** only for a program that a launch loaded. The breakpoints stay.
- **Step over and step out** end when their own call has gone back, also in a routine that calls itself.
  The ND-100 has no call stack: the debugger follows JPL and the jumps back. A routine that goes back
  with a plain JMP to a fixed address is not seen as going back.
- **Exceptions:** no filter is offered; the machine's interrupts do not stop it for the debugger.

## How source files and lines are found (C and assembly)

- Source references: a source file that is not on disk gets a `sourceReference`, and the
  DAP `source` request (`cmd_source`) sends its text.
- Line and file for a stack frame or a stop are looked up in the symbol tables in turn;
  a breakpoint in a source file is resolved through STABS, then MAP, then (for `.s`
  files) the a.out symbols.
- In the ND-100 a.out header every size is in 16-bit words except
  `a_syms`, which is in bytes; breakpoints live in a hash table (`src/cpu/cpu_bkpt.c`,
  `address % HASH_SIZE`, chained, several per address).
