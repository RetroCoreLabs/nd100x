# User Environment C02, English (ND 210518C02)

```sh
python3 tools/installs/user-environment-c02/install.py SOURCE.IMG RESULT.IMG
```

Installs ND's User Environment (log-in control, menus, profiles) with ND's own installer
`UE-INSTALL-C01:PROG` and its command file `UE-INSTAL-EN-C02:COM`, both on the language floppy.

## What it needs

- A lane-2 SINTRAN III VSX/500 L pack that starts XMSG at boot from `(SYSTEM)LOAD-MODE:BATC`
  (the COBOL500 and FORTRAN500 packs under `~/lane2-packs` do). ND names XMSG as a prerequisite.
- Three floppies, fetched from the software archive and checked by md5:

| Floppy | md5 | Holds |
|---|---|---|
| 210518C02-EN-01D | c339bde88a55217fd71d5cf62e744eb5 | installer, English texts and :CONF files, UE-ERMSG-EN-C00:ERR |
| 210518C02-XX-01D | abb222a0b256ad8927bf9b23c7992037 | UE-PMAN, UE-RUN, UE-LOGIN, UE-MENU, UE-MEUTIL, UE-MEMAIN, UE-ST-LAMU |
| 210518C02-XX-02D | a4ee8563f54800d37923bd9e2933e19d | UE-FUNC, UE-PSERVER, NDP-COMPILER-E, the UE program library, DDBTABLES-E07:VTM |

## What it does

As SYSTEM: `@ENTER-DIRECTORY` of the EN floppy, `@(210518C02-EN-01D:FLOPPY-USER)UE-INSTALL-C01`, and
the answers in the script's dialogue table (terminal type 53, A = basic and English modules, ND's
defaults for the rest, no ADP segment, the page hint it prints). The installer creates user
USER-ENVIRONMENT and gives it pages, copies the three floppies, patches the settings into the
programs, loads and dumps UE reentrant (UE-LOAD:MODE), starts the profile server
(`@UE-FUNC-C START`) and enables UE on the terminals (UE-ENABLE:MODE).

Then, as its closing text asks, `@UE-FUNC-C START` is put into `(SYSTEM)LOAD-MODE:BATC` right after
the XMSG start. The pack has no HENT-MODE file; the two HENT-MODE lines it asks for are not added,
because UE's log-in came up after a second boot without them.

## What it changes on the pack

- New user USER-ENVIRONMENT (1230 pages given) with the UE programs, texts and data files
  (UE-USER-PROFILE, UE-TERM-PROFILE, BE-*, UE-LOG-FILE).
- SYSTEM: UE-RENAME-A01:PROG, UE-CH-LAMU-C00:PROG; LOAD-MODE:BATC gets `@UE-FUNC-C START`.
- SCRATCH: USER-ENVIRONMENT made a friend (integration functions on).
- Reentrant subsystems UE-LOGIN-C, UE-RUN-C, UE-FUNC-C, UE-PMAN-C, UE-ME-C, UE-MENU-C; UE enabled
  on the console, so log-in on the console goes through UE from then on.

Not compared file by file before and after in this round.

## The check

After the install: the six reentrant names in LIST-REENTRANT. After a second boot: `UE P.server is
started`, and ESC gives UE's log-in (`Terminal type?`, then `Enter your name`). No UE log-in is made:
the first log-in as SYSTEM defines SYSTEM's UE password, so that is left to the user of the pack.
