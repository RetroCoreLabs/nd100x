# Printer module unit tests
#
# POSIX-only: the printer tests use mkdtemp, which MinGW does not provide, so
# they are skipped on Windows (see the note in the root CMakeLists.txt).
if(NOT PLATFORM_WINDOWS)
    add_executable(test_printer
        test_printer_main.c
        test_pdfwriter.c
        test_escp.c
        test_printjob.c
    )

    target_link_libraries(test_printer PRIVATE ndlib m)

    target_include_directories(test_printer PRIVATE
        ${ND100X_SOURCE_DIR}/src/ndlib
    )

    add_test(NAME printer_tests COMMAND test_printer)
endif()

# HDLC module unit tests

add_executable(test_hdlc
    test_hdlc_main.c
    test_tcp_receive_buffer.c
    test_hdlc_crc.c
    test_hdlc_frame.c
    test_hdlc_link_spec.c
    ${ND100X_SOURCE_DIR}/src/devices/hdlc/tcp_receive_buffer.c
    ${ND100X_SOURCE_DIR}/src/devices/hdlc/hdlc_frame.c
    ${ND100X_SOURCE_DIR}/src/devices/hdlc/hdlc_crc.c
    ${ND100X_SOURCE_DIR}/src/devices/hdlc/hdlc_link_spec.c
)

# The serial transport, end to end through the modem layer, over a
# pseudo-terminal pair (POSIX only; no real serial device is opened).
if(NOT PLATFORM_WINDOWS AND NOT PLATFORM_WASM)
    target_sources(test_hdlc PRIVATE
        test_serial_modem.c
        ${ND100X_SOURCE_DIR}/src/devices/hdlc/modem.c
        ${ND100X_SOURCE_DIR}/src/devices/hdlc/serial_port.c
        # The receive DMA displacement rule. dma_control_blocks.c logs through
        # ndlib, which only this POSIX block links.
        test_hdlc_displacement.c
        ${ND100X_SOURCE_DIR}/src/devices/hdlc/dma_control_blocks.c
        ${ND100X_SOURCE_DIR}/src/devices/hdlc/dma_dcb.c
        ${ND100X_SOURCE_DIR}/src/devices/hdlc/dma_param_buf.c
    )
    # modem.c logs through ndlib and its headers pull in the generated
    # cpu_protos.h / devices_protos.h.
    target_link_libraries(test_hdlc PRIVATE ndlib)
    add_dependencies(test_hdlc cpu devices)
endif()

target_include_directories(test_hdlc PRIVATE
    ${ND100X_SOURCE_DIR}/src/devices/hdlc
    ${ND100X_SOURCE_DIR}/src/devices
    ${ND100X_SOURCE_DIR}/src/ndlib
    ${ND100X_SOURCE_DIR}/src/cpu
)

target_link_libraries(test_hdlc PRIVATE m)

add_test(NAME hdlc_tests COMMAND test_hdlc)

# The HDLC card at IOX level: every register, status bit, interrupt and DMA
# command, plus SINTRAN's init/setup/send/receive IOX sequences. Pins the card
# as SINTRAN sees it; the COM5025 chip model was replaced by a per-card signal
# block without a visible DMA change (src/devices/hdlc/doc/com5025-removal.md). POSIX only: the
# modem layer uses pthreads.
if(NOT PLATFORM_WINDOWS AND NOT PLATFORM_WASM)
    set(HDLC_DIR ${ND100X_SOURCE_DIR}/src/devices/hdlc)
    add_executable(test_hdlc_iox
        test_hdlc_iox.c
        ${ND100X_SOURCE_DIR}/src/devices/device.c
        ${HDLC_DIR}/device_hdlc.c
        ${HDLC_DIR}/hdlc_signals.c
        ${HDLC_DIR}/dma_control_blocks.c
        ${HDLC_DIR}/dma_dcb.c
        ${HDLC_DIR}/dma_engine.c
        ${HDLC_DIR}/dma_param_buf.c
        ${HDLC_DIR}/dma_receiver.c
        ${HDLC_DIR}/dma_transmitter.c
        ${HDLC_DIR}/hdlc_frame.c
        ${HDLC_DIR}/hdlc_crc.c
        ${HDLC_DIR}/tcp_receive_buffer.c
        ${HDLC_DIR}/modem.c
        ${HDLC_DIR}/serial_port.c
        ${HDLC_DIR}/hdlc_link_spec.c
    )
    target_include_directories(test_hdlc_iox PRIVATE
        ${ND100X_SOURCE_DIR}/src/devices
        ${ND100X_SOURCE_DIR}/src/cpu
        ${ND100X_SOURCE_DIR}/src/machine
        ${ND100X_SOURCE_DIR}/src/ndlib
        ${ND100X_SOURCE_DIR}/src
    )
    target_link_libraries(test_hdlc_iox PRIVATE ndlib m)
    add_dependencies(test_hdlc_iox cpu devices)
    add_test(NAME hdlc_iox_tests COMMAND test_hdlc_iox)
    set_tests_properties(hdlc_iox_tests PROPERTIES PASS_REGULAR_EXPRESSION "TB_RESULT: PASS")

    # Two cards at once: each card has its own chip signal block
    # (src/devices/hdlc/hdlc_signals.h), so one card's registers and resets
    # never reach the other.
    add_test(NAME hdlc_iox_two_cards COMMAND test_hdlc_iox --two-cards)
    set_tests_properties(hdlc_iox_two_cards PROPERTIES
        PASS_REGULAR_EXPRESSION "TB_RESULT: PASS")

    # nd100x's HDLC card and LOKI's HDLC card core talk to each other over a
    # real TCP connection on the loopback address, 200 frames each way, MD5
    # checked frame by frame. LOKI's card core is NOT part of this repository:
    # give its folder (the NDDeviceCore library inside a LOKI checkout) with
    # -DND100X_NDDEVICECORE_DIR=<path>. Without it this test is not added.
    set(ND100X_NDDEVICECORE_DIR "" CACHE PATH
        "LOKI NDDeviceCore folder for the nd100x <-> LOKI HDLC test (optional)")
    if(ND100X_NDDEVICECORE_DIR AND EXISTS "${ND100X_NDDEVICECORE_DIR}/src/nd_hdlc.c")
        set(_ndc ${ND100X_NDDEVICECORE_DIR})
        add_executable(test_hdlc_loki_interop
            test_hdlc_loki_interop.c
            ${ND100X_SOURCE_DIR}/src/devices/device.c
            ${HDLC_DIR}/device_hdlc.c
            ${HDLC_DIR}/hdlc_signals.c
            ${HDLC_DIR}/dma_control_blocks.c
            ${HDLC_DIR}/dma_dcb.c
            ${HDLC_DIR}/dma_engine.c
            ${HDLC_DIR}/dma_param_buf.c
            ${HDLC_DIR}/dma_receiver.c
            ${HDLC_DIR}/dma_transmitter.c
            ${HDLC_DIR}/hdlc_frame.c
            ${HDLC_DIR}/hdlc_crc.c
            ${HDLC_DIR}/tcp_receive_buffer.c
            ${HDLC_DIR}/modem.c
            ${HDLC_DIR}/serial_port.c
            ${HDLC_DIR}/hdlc_link_spec.c
            ${_ndc}/src/nd_hdlc.c
            ${_ndc}/src/nd_hdlc_dma.c
            ${_ndc}/src/nd_hdlc_signals.c
            ${_ndc}/src/nd_dma.c
            ${_ndc}/src/nd_device.c
            ${_ndc}/src/nd_trace.c
        )
        target_include_directories(test_hdlc_loki_interop PRIVATE
            ${ND100X_SOURCE_DIR}/src/devices
            ${ND100X_SOURCE_DIR}/src/cpu
            ${ND100X_SOURCE_DIR}/src/machine
            ${ND100X_SOURCE_DIR}/src/ndlib
            ${ND100X_SOURCE_DIR}/src
            ${_ndc}/include
            ${_ndc}/src
        )
        target_link_libraries(test_hdlc_loki_interop PRIVATE ndlib m)
        add_dependencies(test_hdlc_loki_interop cpu devices)
        add_test(NAME hdlc_loki_interop COMMAND test_hdlc_loki_interop)
        set_tests_properties(hdlc_loki_interop PROPERTIES
            PASS_REGULAR_EXPRESSION "TB_RESULT: PASS"
            TIMEOUT 300)

        # nd100x with LOKI's disc controllers in place of its own: SINTRAN
        # and ND's test programs on the code of the LOKI card (loki_discs.c). A
        # program to run by hand or from tools/nd100x_expect.py, so no add_test().
        if(TARGET nd100x AND NOT APPLE)
            get_target_property(_nx_src nd100x SOURCES)
            get_target_property(_nx_dir nd100x SOURCE_DIR)
            get_target_property(_nx_inc nd100x INCLUDE_DIRECTORIES)
            get_target_property(_nx_def nd100x COMPILE_DEFINITIONS)
            get_target_property(_nx_lib nd100x LINK_LIBRARIES)
            set(_nx_files)
            foreach(_f IN LISTS _nx_src)
                if(NOT IS_ABSOLUTE "${_f}" AND NOT _f MATCHES "^\\$<")
                    set(_f ${_nx_dir}/${_f})
                endif()
                list(APPEND _nx_files ${_f})
            endforeach()
            add_executable(nd100x_loki_discs
                ${_nx_files}
                loki_discs.c
                loki_discs_core.c
                ${_ndc}/src/nd_device.c
                ${_ndc}/src/nd_dma.c
                ${_ndc}/src/nd_storage.c
                ${_ndc}/src/nd_smd.c
                ${_ndc}/src/nd_floppy_dma.c
                ${_ndc}/src/nd_winchester.c
                ${_ndc}/src/nd_ncr5386.c
                ${_ndc}/src/nd_scsi.c
                ${_ndc}/src/nd_scsi_target.c
                ${_ndc}/src/nd_scsi_disc.c
                ${_ndc}/src/nd_scsi_tape.c
                ${_ndc}/src/nd_tape.c
                ${_ndc}/src/nd_trace.c)
            target_include_directories(nd100x_loki_discs PRIVATE ${_nx_inc}
                ${ND100X_SOURCE_DIR}/src/devices/scsi ${_ndc}/include ${_ndc}/src)
            target_compile_definitions(nd100x_loki_discs PRIVATE ${_nx_def})
            target_link_libraries(nd100x_loki_discs PRIVATE ${_nx_lib})
            target_link_options(nd100x_loki_discs PRIVATE
                -Wl,--wrap=smd_create_device -Wl,--wrap=floppy_dma_create_device
                -Wl,--wrap=wd_create_winchester_device -Wl,--wrap=scsi_create_device
                -Wl,--wrap=scsi_set_unit_type
                -Wl,--wrap=devmgr_read -Wl,--wrap=devmgr_write)
            add_dependencies(nd100x_loki_discs nd100x)
        endif()
    else()
        message(STATUS "nd100x <-> LOKI HDLC test not added: set -DND100X_NDDEVICECORE_DIR=<LOKI checkout>/lib/NDDeviceCore to add it")
    endif()
endif()

# ---------------------------------------------------------------------------
# nd100x --pipe TPE INSTRUCTION regression gate (ND-120), driven by tools/nd100x_expect.py
# The floppy path comes from -DNDX_TPE_FLOPPY=... (or $ND100X_TPE_FLOPPY, or the
# script default). If Python is missing the test is not registered; if the image is
# missing the script exits 2, which CMake treats as SKIPPED (SKIP_RETURN_CODE), so a
# machine without the (non-redistributable) TPE image never sees a red failure.
if(NOT PLATFORM_WASM AND NOT PLATFORM_RISCV)
    find_program(PYTHON_EXECUTABLE NAMES python3 python)
    if(PYTHON_EXECUTABLE)
        set(NDX_TPE_FLOPPY "" CACHE FILEPATH "TPE diagnostic floppy image for the nd100x pipe regression test")
        add_test(
            NAME nd120_tpe_pipe
            COMMAND ${PYTHON_EXECUTABLE}
                    ${ND100X_SOURCE_DIR}/tools/examples/tpe_instruction_nd120.py
                    ${NDX_TPE_FLOPPY}
        )
        set_tests_properties(nd120_tpe_pipe PROPERTIES
            SKIP_RETURN_CODE 2      # exit 2 = image not found -> SKIPPED, not failed
            TIMEOUT 180             # a full TPE boot + INSTRUCTION run
            LABELS "integration;nd120;pipe"
            ENVIRONMENT "ND100X_EXE=$<TARGET_FILE:nd100x>"
        )
    else()
        message(STATUS "Python not found - skipping the nd120_tpe_pipe integration test")
    endif()
endif()

# tools/nd100x_expect.py unit tests: the --pipe control frame byte for byte, and the
# whole driver (typing, waiting, SINTRAN login, floppy swap, image copies, log
# filter, transcript, shutdown) against tests/fake_nd100x_pipe.py. No emulator and
# no disc image needed, so it runs on every desktop build.
if(NOT PLATFORM_WASM AND NOT PLATFORM_RISCV)
    find_program(PYTHON_EXECUTABLE NAMES python3 python)
    if(PYTHON_EXECUTABLE)
        add_test(
            NAME nd100x_expect_unit
            COMMAND ${PYTHON_EXECUTABLE} ${ND100X_SOURCE_DIR}/tests/test_nd100x_expect.py
        )
        set_tests_properties(nd100x_expect_unit PROPERTIES
            TIMEOUT 120
            LABELS "unit;pipe"
        )
        # The verdict of tools/tpe_autorun.py (it uses a pty: not on Windows).
        if(NOT WIN32)
            add_test(
                NAME tpe_autorun_unit
                COMMAND ${PYTHON_EXECUTABLE} ${ND100X_SOURCE_DIR}/tests/test_tpe_autorun.py
            )
            set_tests_properties(tpe_autorun_unit PROPERTIES
                TIMEOUT 60
                LABELS "unit"
            )
        endif()
        # The Backup Manager parameter-file rewrite the B02 install script does
        # (tools/installs/backup-manager-b02/bm_parameter.py), on bytes only.
        add_test(
            NAME bm_parameter_unit
            COMMAND ${PYTHON_EXECUTABLE} ${ND100X_SOURCE_DIR}/tests/test_bm_parameter.py
        )
        set_tests_properties(bm_parameter_unit PROPERTIES
            TIMEOUT 60
            LABELS "unit"
        )
        # Machine flags on the command line win over a --config INI on a real boot,
        # not only in --show-config (BUGS.md L1). Short runs of the built nd100x.
        add_test(
            NAME cli_over_ini_unit
            COMMAND ${PYTHON_EXECUTABLE} ${ND100X_SOURCE_DIR}/tests/test_cli_over_ini.py
        )
        set_tests_properties(cli_over_ini_unit PROPERTIES
            TIMEOUT 120
            LABELS "unit"
            ENVIRONMENT "ND100X_EXE=$<TARGET_FILE:nd100x>"
        )
        # A LF typed on the local console: CR by default, 012 with --console-lf=lf or
        # [runtime] console_lf = lf; the command line wins. Short --pipe runs of nd100x.
        add_test(
            NAME console_lf_unit
            COMMAND ${PYTHON_EXECUTABLE} ${ND100X_SOURCE_DIR}/tests/test_console_lf.py
        )
        set_tests_properties(console_lf_unit PROPERTIES
            TIMEOUT 120
            LABELS "unit"
            ENVIRONMENT "ND100X_EXE=$<TARGET_FILE:nd100x>"
        )
        # The console over telnet for a machine with no screen: --telnet-console or
        # [runtime] telnet_console = on. Short runs of nd100x with a socket client.
        add_test(
            NAME telnet_console_unit
            COMMAND ${PYTHON_EXECUTABLE} ${ND100X_SOURCE_DIR}/tests/test_telnet_console.py
        )
        set_tests_properties(telnet_console_unit PROPERTIES
            TIMEOUT 240
            LABELS "unit"
            ENVIRONMENT "ND100X_EXE=$<TARGET_FILE:nd100x>"
        )
        # The state machine every install script answers ND's installers with
        # (tools/installs/dialogue.py) and the install scripts' own tables, against
        # a stand-in machine replaying real transcripts; no emulator.
        add_test(
            NAME install_dialogue_unit
            COMMAND ${PYTHON_EXECUTABLE} ${ND100X_SOURCE_DIR}/tests/test_install_dialogue.py
        )
        set_tests_properties(install_dialogue_unit PROPERTIES
            TIMEOUT 60
            LABELS "unit"
        )
    endif()
endif()

# 32-bit FPP instruction-level test (handoff item 6.8)
#
# Generates a tiny BPUN on the fly, boots it in the REAL emulator with --trace
# in both --fpp=32 and default (48-bit) mode, and proves from the trace that the
# 32-bit operand fetch reads exactly TWO words (poison at EA+2) and that NLZ
# leaves T untouched. Skips (exit 2) if the nd100x binary is missing.
if(NOT PLATFORM_WASM AND NOT PLATFORM_RISCV)
    find_program(PYTHON_EXECUTABLE NAMES python3 python)
    if(PYTHON_EXECUTABLE)
        add_test(
            NAME fpp32_instr
            COMMAND ${PYTHON_EXECUTABLE}
                    ${ND100X_SOURCE_DIR}/tests/test_fpp32_instr.py
                    $<TARGET_FILE:nd100x>
        )
        set_tests_properties(fpp32_instr PROPERTIES
            SKIP_RETURN_CODE 2
            TIMEOUT 120
            LABELS "integration;fpp"
        )
    endif()
endif()

# Floppy/disk catalog API tests
#
# floppydb.c is linked in DIRECTLY together with the bundled cJSON parser and a
# stub download_file() provided by test_floppydb.c, so the catalog parse/search
# logic is exercised WITHOUT the network (libcurl) or the machine. This is why the
# test runs on every build, including Windows w64devkit where libcurl is absent.
add_executable(test_floppydb
    test_floppydb.c
    ${ND100X_SOURCE_DIR}/src/ndlib/floppydb.c
    ${ND100X_SOURCE_DIR}/external/cJSON/cJSON.c
)

target_include_directories(test_floppydb PRIVATE
    ${ND100X_SOURCE_DIR}/src/ndlib
    ${ND100X_SOURCE_DIR}/src/machine
    ${ND100X_SOURCE_DIR}/src/cpu
    ${ND100X_SOURCE_DIR}/external/cJSON
)

target_link_libraries(test_floppydb PRIVATE m)

if(PLATFORM_WINDOWS)
    # machine_types.h -> cpu_types.h pulls in windows.h / timeBeginPeriod().
    target_link_libraries(test_floppydb PRIVATE winmm)
endif()

add_test(NAME floppydb_tests COMMAND test_floppydb)

# DRUM device unit tests
#
# device_drum.c is linked in DIRECTLY together with fake Device_* infrastructure
# provided by test_drum.c (fake DMA memory + delayed-IO), so the drum's register
# handlers and transfer engine are exercised without the machine or a disk image.
add_executable(test_drum
    test_drum.c
    ${ND100X_SOURCE_DIR}/src/devices/drum/device_drum.c
)

target_include_directories(test_drum PRIVATE
    ${ND100X_SOURCE_DIR}/src/devices/drum
    ${ND100X_SOURCE_DIR}/src/devices
    ${ND100X_SOURCE_DIR}/src/ndlib
    ${ND100X_SOURCE_DIR}/src/cpu
)

target_link_libraries(test_drum PRIVATE m)

# device_drum.c #includes the generated devices_protos.h; force the devices
# target (which runs mkptypes to emit it) to build first.
add_dependencies(test_drum devices)

add_test(NAME drum_tests COMMAND test_drum)

# CDC system-disc device unit tests
#
# device_cdc.c is linked in DIRECTLY together with fake Device_* infrastructure
# provided by test_cdc.c (fake DMA memory + delayed-IO), so the disc's register
# handlers, transfer engine and backing-file logic are exercised without the
# machine or the CPU memory subsystem.
add_executable(test_cdc
    test_cdc.c
    ${ND100X_SOURCE_DIR}/src/devices/cdc/device_cdc.c
)

target_include_directories(test_cdc PRIVATE
    ${ND100X_SOURCE_DIR}/src/devices/cdc
    ${ND100X_SOURCE_DIR}/src/devices
    ${ND100X_SOURCE_DIR}/src/ndlib
    ${ND100X_SOURCE_DIR}/src/cpu
)

target_link_libraries(test_cdc PRIVATE m)

# device_cdc.c #includes the generated devices_protos.h; force the devices
# target (which runs mkptypes to emit it) to build first.
add_dependencies(test_cdc devices)

add_test(NAME cdc_tests COMMAND test_cdc)
# CPU packed-decimal (BCD) instruction tests
#
# bcd.c is linked in DIRECTLY (not via libcpu) together with fake
# MemoryRead/MemoryWrite and a fake register file provided by test_bcd.c, so the
# decimal engine is exercised through its real ndfunc_* entry points without
# pulling in the machine, the devices or a disk image.
add_executable(test_bcd
    test_bcd.c
    ${ND100X_SOURCE_DIR}/src/cpu/bcd.c
)

target_include_directories(test_bcd PRIVATE
    ${ND100X_SOURCE_DIR}/src/cpu
    ${ND100X_SOURCE_DIR}/src/ndlib
)

target_link_libraries(test_bcd PRIVATE m)

if(PLATFORM_WINDOWS)
    # cpu_types.h pulls in windows.h and timeBeginPeriod() for sleep_ms().
    target_link_libraries(test_bcd PRIVATE winmm)
endif()

# bcd.c #includes the generated cpu_protos.h; force the cpu target (which
# runs mkptypes to emit it) to build first.
add_dependencies(test_bcd cpu)

add_test(NAME bcd_tests COMMAND test_bcd)

# CPU floating point tests
#
# float.c is linked in DIRECTLY (not via libcpu) together with a fake register
# file and a fake setbit() provided by test_float.c, so the FP engine is
# exercised without the machine, the devices or a disk image. Contains the
# 48-bit regression lock (captured 2026-07-27) plus the 32-bit FPP tests.
add_executable(test_float
    test_float.c
    ${ND100X_SOURCE_DIR}/src/cpu/float.c
)

target_include_directories(test_float PRIVATE
    ${ND100X_SOURCE_DIR}/src/cpu
    ${ND100X_SOURCE_DIR}/src/ndlib
)

target_link_libraries(test_float PRIVATE m)

if(PLATFORM_WINDOWS)
    # cpu_types.h pulls in windows.h and timeBeginPeriod() for sleep_ms().
    target_link_libraries(test_float PRIVATE winmm)
endif()

# float.c #includes the generated cpu_protos.h; force the cpu target (which
# runs mkptypes to emit it) to build first.
add_dependencies(test_float cpu)

add_test(NAME float_tests COMMAND test_float)

# Machine config (INI model) unit tests
#
# machine_config.c is linked in DIRECTLY; it is self-contained (headers only),
# so the [machine] fpp key's defaults / round trip / validation are exercised
# without the machine or any device. POSIX-only (mkdtemp), like test_printer.
if(NOT PLATFORM_WINDOWS)
    add_executable(test_machine_config
        test_machine_config.c
        ${ND100X_SOURCE_DIR}/src/machine/machine_config.c
        # The JSON export is the browser's view of the SAME config, so it is
        # tested beside the parser rather than left to be noticed in a UI.
        ${ND100X_SOURCE_DIR}/src/machine/machine_config_json.c
        # machine_config.c resolves 'cpu = ND110CX' through the model table.
        # A table of names, nothing else - it keeps this test free of the
        # machine and the devices, which is the point of building it this way.
        ${ND100X_SOURCE_DIR}/src/cpu/cpu_model.c
        # [controller.hdlc.N] baud is checked against the HDLC link spec's
        # list of rates; also a plain table, no device code.
        ${ND100X_SOURCE_DIR}/src/devices/hdlc/hdlc_link_spec.c
    )

    target_include_directories(test_machine_config PRIVATE
        ${ND100X_SOURCE_DIR}/src/machine
        ${ND100X_SOURCE_DIR}/src/cpu
        ${ND100X_SOURCE_DIR}/src/ndlib
        ${ND100X_SOURCE_DIR}/src/devices
        ${ND100X_SOURCE_DIR}/src
    )

    target_link_libraries(test_machine_config PRIVATE m)

    # machine_config.h -> machine_types.h #includes the generated cpu_protos.h;
    # force the cpu target (which runs mkptypes to emit it) to build first.
    add_dependencies(test_machine_config cpu)

    add_test(NAME machine_config_tests COMMAND test_machine_config)
endif()

# RTC time-base unit tests
#
# device_rtc.c is linked in DIRECTLY with the four Device_* helpers stubbed in
# the test, so no device manager or machine is involved. Verifies the ticks
# mode pulse period (10550 calls) and the wall mode ~50 Hz host-time rate.
# POSIX-only (clock_gettime/nanosleep usage in the test), like test_printer.
if(NOT PLATFORM_WINDOWS)
    add_executable(test_rtc
        test_rtc.c
        ${ND100X_SOURCE_DIR}/src/devices/rtc/device_rtc.c
    )

    target_include_directories(test_rtc PRIVATE
        ${ND100X_SOURCE_DIR}/src/devices
        ${ND100X_SOURCE_DIR}/src/ndlib
        ${ND100X_SOURCE_DIR}/src
    )

    target_link_libraries(test_rtc PRIVATE m)

    # device_rtc.c #includes the generated devices_protos.h; force the devices
    # target (which runs mkptypes to emit it) to build first.
    add_dependencies(test_rtc devices)

    add_test(NAME rtc_tests COMMAND test_rtc)
endif()

# The front panel's clock (30 years back). POSIX-only: setenv of TZ.
if(NOT PLATFORM_WINDOWS)
    add_executable(test_panel_time
        test_panel_time.c
        ${ND100X_SOURCE_DIR}/src/devices/panel/panel.c
    )
    target_include_directories(test_panel_time PRIVATE
        ${ND100X_SOURCE_DIR}/src/devices
        ${ND100X_SOURCE_DIR}/src/ndlib
        ${ND100X_SOURCE_DIR}/src
    )
    add_dependencies(test_panel_time devices)
    add_test(NAME panel_time_tests COMMAND test_panel_time)
endif()

# Shell unit tests
#
# test_shell.c #includes the REAL src/frontend/nd100x/nd100x_shell.c so the
# file-static command functions are tested exactly as shipped; program_load()
# and the gReg register file are stubbed inside the test, so no machine/CPU
# library is linked. HAVE_READLINE is intentionally left undefined so the shell
# uses its plain-fgets input path.
add_executable(test_shell
    test_shell.c
    ${ND100X_SOURCE_DIR}/src/ndmon/nd100_run.c
    ${ND100X_SOURCE_DIR}/src/ndlib/ndlib.c
)

target_include_directories(test_shell PRIVATE
    ${ND100X_SOURCE_DIR}/src/frontend/nd100x
    ${ND100X_SOURCE_DIR}/src/ndmon
    ${ND100X_SOURCE_DIR}/src/machine
    ${ND100X_SOURCE_DIR}/src/cpu
    ${ND100X_SOURCE_DIR}/src/ndlib
    ${ND100X_SOURCE_DIR}/src
    ${ND100X_BINARY_DIR}
)

target_link_libraries(test_shell PRIVATE m)

if(PLATFORM_WINDOWS)
    # cpu_types.h pulls in windows.h and timeBeginPeriod() for sleep_ms().
    target_link_libraries(test_shell PRIVATE winmm)
endif()

# nd100x_shell.c #includes the generated ndlib_protos.h, machine_protos.h and
# cpu_protos.h; force the targets that run mkptypes to build first.
add_dependencies(test_shell cpu machine_protos_gen ndlib)

add_test(NAME shell_tests COMMAND test_shell)

# :PROG loader unit tests
#
# test_load_prog.c #includes the REAL src/ndlib/load_prog.c and stubs
# WritePhysicalMemory + the disasm hook, so the header parse and bank load math
# are tested without the machine or CPU.
add_executable(test_load_prog
    test_load_prog.c
    ${ND100X_SOURCE_DIR}/src/ndlib/ndlib.c
)

target_include_directories(test_load_prog PRIVATE
    ${ND100X_SOURCE_DIR}/src/ndlib
    ${ND100X_SOURCE_DIR}/src/cpu
    ${ND100X_SOURCE_DIR}/src/machine
    ${ND100X_SOURCE_DIR}/src
    ${ND100X_BINARY_DIR}
)

target_link_libraries(test_load_prog PRIVATE m)

if(PLATFORM_WINDOWS)
    target_link_libraries(test_load_prog PRIVATE winmm)
endif()

# load_prog.c #includes the generated ndlib_protos.h; force the ndlib target
# (which runs mkptypes to emit it) to build first.
add_dependencies(test_load_prog ndlib)

add_test(NAME load_prog_tests COMMAND test_load_prog)

# BPUN loader unit tests: test_load_bpun.c #includes the REAL src/ndlib/load_bpun.c
# (same pattern as test_load_prog). Checks that a file with an empty preamble
# (DMAC-1915G:BPUN) reports no start address.
add_executable(test_load_bpun
    test_load_bpun.c
    ${ND100X_SOURCE_DIR}/src/ndlib/ndlib.c
)
target_include_directories(test_load_bpun PRIVATE
    ${ND100X_SOURCE_DIR}/src/ndlib
    ${ND100X_SOURCE_DIR}/src/cpu
    ${ND100X_SOURCE_DIR}/src/machine
    ${ND100X_SOURCE_DIR}/src
    ${ND100X_BINARY_DIR}
)
target_link_libraries(test_load_bpun PRIVATE m)
if(PLATFORM_WINDOWS)
    target_link_libraries(test_load_bpun PRIVATE winmm)
endif()
add_dependencies(test_load_bpun ndlib)
add_test(NAME load_bpun_tests COMMAND test_load_bpun)

# How nd100_run_execute says a run ended: MON 0B gives ENDED, an unknown MON gives MON_STOP,
# with no host handler and with one on a second thread that gives its glue (mon_glue).
# POSIX-only (mkdtemp), like test_machine_config.
if(ND100X_WITH_NDMON AND TARGET nd100_run AND NOT PLATFORM_WINDOWS)
    find_package(Threads REQUIRED)
    add_executable(test_run_end test_run_end.c)
    target_link_libraries(test_run_end PRIVATE nd100_run Threads::Threads)
    add_test(NAME run_end_tests COMMAND test_run_end)
    if(DEBUGGER_ENABLED AND TARGET dap_objects)
        # A debugger on the dump of an ended program: the answers are those at the stop.
        add_executable(test_dap_dump test_dap_dump.c)
        target_include_directories(test_dap_dump PRIVATE
            ${ND100X_SOURCE_DIR}/src/debugger
            ${ND100X_SOURCE_DIR}/external/libdap/libdap/include
            ${ND100X_SOURCE_DIR}/external/libsymbols/include)
        target_link_libraries(test_dap_dump PRIVATE
            ${ND_LINK_GROUP_BEGIN} nd100_run cpu machine devices debugger ndlib ${ND_LINK_GROUP_END} cjson_objects m)
        add_test(NAME dap_dump COMMAND test_dap_dump)
        find_program(PYTHON_EXECUTABLE NAMES python3 python)
        if(PYTHON_EXECUTABLE)
            add_test(NAME dump_dap
                COMMAND ${PYTHON_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/dump_dap.py
                        $<TARGET_FILE:nd100x> $<TARGET_FILE:test_dap_dump>)
            set_tests_properties(dump_dap PROPERTIES TIMEOUT 120)
            # a client that leaves leaves the machine running, and the next one is served (BUGS D1)
            add_test(NAME dap_reconnect
                COMMAND ${PYTHON_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/dap_reconnect.py $<TARGET_FILE:nd100x>)
            set_tests_properties(dap_reconnect PROPERTIES TIMEOUT 120)
            # stepping, breakpoints, launch, events and slow clients over a real connection, in
            # three parts that can run side by side (each has its own port and folder)
            foreach(part 1 2 3)
                add_test(NAME dap_debugger_${part}
                    COMMAND ${PYTHON_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/dap_debugger.py
                            $<TARGET_FILE:nd100x> --part ${part}/3)
                set_tests_properties(dap_debugger_${part} PROPERTIES TIMEOUT 180)
            endforeach()
        endif()
    endif()
    # A program in a session of its own reads its terminal input from that session's
    # console, not the shell's (the input wait in src/ndmon/nd100x_ndmon.c; sintranx S11).
    add_executable(test_run_console test_run_console.c)
    find_package(Threads REQUIRED)
    target_link_libraries(test_run_console PRIVATE nd100_run Threads::Threads)
    add_test(NAME run_console_tests COMMAND test_run_console)
    # Not a test: what tools/speed-compare.sh runs.
    add_executable(speed_run speed_run.c)
    target_link_libraries(speed_run PRIVATE nd100_run)
    # cpu_run returns to its caller when every instruction faults.
    add_executable(test_fault_loop test_fault_loop.c)
    target_link_libraries(test_fault_loop PRIVATE nd100_run)
    add_test(NAME fault_loop_tests COMMAND test_fault_loop)
    # The code and write recorder (src/cpu/cpu_recorder.h).
    add_executable(test_recorder test_recorder.c)
    target_link_libraries(test_recorder PRIVATE nd100_run)
    add_test(NAME recorder_tests COMMAND test_recorder)
endif()


# Winchester disc controller unit tests
#
# device_winchester.c + disk_winchester.c are linked in DIRECTLY together with the
# fake Device_* infrastructure in test_winchester.c, so the controller's real
# register handlers and transfer engine run without the machine or the CPU
# memory subsystem. Same pattern as the CDC and drum tests above.
add_executable(test_winchester
    test_winchester.c
    ${ND100X_SOURCE_DIR}/src/devices/winchester/device_winchester.c
    ${ND100X_SOURCE_DIR}/src/devices/winchester/disk_winchester.c
)

target_include_directories(test_winchester PRIVATE
    ${ND100X_SOURCE_DIR}/src/devices/winchester
    ${ND100X_SOURCE_DIR}/src/devices
    ${ND100X_SOURCE_DIR}/src/ndlib
    ${ND100X_SOURCE_DIR}/src/cpu
)

target_link_libraries(test_winchester PRIVATE m)

add_dependencies(test_winchester devices)

add_test(NAME winchester_tests COMMAND test_winchester)

# The Winchester controller with both units: own files, own arms, own geometry,
# seek before transfer, master clear, Write Format and the bad track flag, the
# test mode loop of ND-11.015.01 sec 5.4, an empty unit and a late mount.
# device_winchester.c is INCLUDED by the test so its per-unit state can be
# checked. A real pack is used only when ND100X_WD_TEST_IMAGE names one (set
# below when the SINTRAN M pack is beside this tree - it is not in the
# repository, only its .bz2 is); the test reads a temporary copy of it.
add_executable(test_winchester_units
    test_winchester_units.c
    ${ND100X_SOURCE_DIR}/src/devices/winchester/disk_winchester.c
    ${ND100X_SOURCE_DIR}/src/devices/device.c
)

target_include_directories(test_winchester_units PRIVATE
    ${ND100X_SOURCE_DIR}/src/devices
    ${ND100X_SOURCE_DIR}/src/cpu
    ${ND100X_SOURCE_DIR}/src/machine
    ${ND100X_SOURCE_DIR}/src/ndlib
    ${ND100X_SOURCE_DIR}/src
)

target_link_libraries(test_winchester_units PRIVATE ${ND_LINK_GROUP_BEGIN} ndlib ${ND_LINK_GROUP_END} m)
add_dependencies(test_winchester_units cpu devices)

add_test(NAME winchester_units_tests COMMAND test_winchester_units)
if(EXISTS ${ND100X_SOURCE_DIR}/WD0-SINTRAN-M.IMG)
    set_tests_properties(winchester_units_tests PROPERTIES
        ENVIRONMENT "ND100X_WD_TEST_IMAGE=${ND100X_SOURCE_DIR}/WD0-SINTRAN-M.IMG")
endif()

# Floppy DMA controller (3112) test-mode unit tests
#
# device_floppy_dma.c is linked in DIRECTLY together with the fake Device_*
# infrastructure in test_floppy_dma_testmode.c (fake DMA memory, delayed-IO and
# an in-memory diskette behind the block callbacks), so the controller's real
# IOX handlers and its test mode (control word bit 3, tests 0-25 as the Z80
# firmware ROM 34300G does them) run without the machine or an image file.
add_executable(test_floppy_dma_testmode
    test_floppy_dma_testmode.c
    ${ND100X_SOURCE_DIR}/src/devices/floppy/device_floppy_dma.c
)

target_include_directories(test_floppy_dma_testmode PRIVATE
    ${ND100X_SOURCE_DIR}/src/devices/floppy
    ${ND100X_SOURCE_DIR}/src/devices
    ${ND100X_SOURCE_DIR}/src/ndlib
    ${ND100X_SOURCE_DIR}/src/cpu
)

target_link_libraries(test_floppy_dma_testmode PRIVATE m)

# device_floppy_dma.c #includes the generated devices_protos.h; force the devices
# target (which runs mkptypes to emit it) to build first.
add_dependencies(test_floppy_dma_testmode devices)

add_test(NAME floppy_dma_testmode_tests COMMAND test_floppy_dma_testmode)

# Winchester conformance-trace driver.
#
# Walks the shared sequence in wd_conformance_seq.h against this repository's
# synchronous Winchester model and prints a canonical trace. Its counterpart
# is the portable Pi Pico core's test/wd_trace.c, which walks a byte-identical
# copy of that header against an asynchronous phase machine. DIFFING the two
# traces is what proves the port is bit-identical rather than merely similar.
#
# Deliberately NOT an add_test(): it has no verdict of its own - the diff is
# the verdict, and the other half of it lives in a different repository.
add_executable(wd_trace
    wd_trace.c
    ${ND100X_SOURCE_DIR}/src/devices/winchester/device_winchester.c
    ${ND100X_SOURCE_DIR}/src/devices/winchester/disk_winchester.c
)

target_include_directories(wd_trace PRIVATE
    ${ND100X_SOURCE_DIR}/src/devices/winchester
    ${ND100X_SOURCE_DIR}/src/devices
    ${ND100X_SOURCE_DIR}/src/ndlib
    ${ND100X_SOURCE_DIR}/src/cpu
)

target_link_libraries(wd_trace PRIVATE m)

add_dependencies(wd_trace devices)

# ---------------------------------------------------------------------------
# machine-profiles.js - the named machine configuration store for the Glass UI.
# A node test, not a headless-browser one like test_glass_windows: the module
# touches nothing but window and localStorage, both stubbed in the test, so a
# browser would only add a dependency CI may not have. Skipped, not failed,
# where node is absent - a missing tool is not a broken store.
# ---------------------------------------------------------------------------
find_program(NODE_EXECUTABLE NAMES node nodejs)
if(NODE_EXECUTABLE)
    add_test(NAME machine_profiles_tests
             COMMAND ${NODE_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_machine_profiles.js)
    # machine-form.js carries over every INI section the form does not edit.
    # Get that wrong and Save deletes [runtime] - telnet port, throttle,
    # charset, drum and CDC images, memory size - with nothing to say so.
    add_test(NAME machine_form_tests
             COMMAND ${NODE_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_machine_form.js)
else()
    message(STATUS "tests: node not found - skipping machine_profiles_tests")
endif()

# Logger unit tests (category/level logger in src/ndlib/log.c)
add_executable(test_log
    test_log.c
    ${ND100X_SOURCE_DIR}/src/ndlib/log.c
)
target_include_directories(test_log PRIVATE ${ND100X_SOURCE_DIR}/src/ndlib)
if(NOT BUILD_WASM)
    find_package(Threads REQUIRED)
    target_link_libraries(test_log PRIVATE Threads::Threads)
endif()
add_test(NAME log_tests COMMAND test_log)

# Tests that compile source files on their own (without the ndlib library,
# which contains the logger) need log.c for the LOG() calls in those files.
get_property(_log_test_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(_t IN LISTS _log_test_targets)
    get_target_property(_type ${_t} TYPE)
    get_target_property(_libs ${_t} LINK_LIBRARIES)
    if(_type STREQUAL "EXECUTABLE" AND NOT _t STREQUAL "test_log" AND NOT "ndlib" IN_LIST _libs)
        target_sources(${_t} PRIVATE ${ND100X_SOURCE_DIR}/src/ndlib/log.c)
        if(NOT BUILD_WASM)
            target_link_libraries(${_t} PRIVATE Threads::Threads)
        endif()
    endif()
endforeach()

# House C standard for every test target defined in this directory.
get_property(_house_test_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(_t IN LISTS _house_test_targets)
    get_target_property(_type ${_t} TYPE)
    if(_type STREQUAL "EXECUTABLE")
        nd100x_apply_house_standard(${_t})
        # The tests check with assert(); a Release build defines NDEBUG and
        # would compile every check away, so keep them in all build types.
        target_compile_options(${_t} PRIVATE -UNDEBUG)
    endif()
endforeach()

# Physical memory bank table + LOCAL/MPM5 ECC probe unit tests
#
# cpu_mms.c is linked in DIRECTLY (it is the file under test) ahead of libcpu, so
# the test always exercises the source tree and never a stale archive member. The
# rest of the emulator comes from the static libraries because the physical
# read/write path reaches cpu_interrupt() and the log; the test itself calls no
# device and never starts the CPU (it installs a register set by hand instead of
# cpu_init(), which would also build the paging and dispatch tables).
add_executable(test_memory_banks
    test_memory_banks_main.c
    test_memory_banks.c
    ${ND100X_SOURCE_DIR}/src/cpu/cpu_mms.c
)

target_include_directories(test_memory_banks PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${ND100X_SOURCE_DIR}/src
    ${ND100X_SOURCE_DIR}/src/cpu
    ${ND100X_SOURCE_DIR}/src/machine
    ${ND100X_SOURCE_DIR}/src/devices
    ${ND100X_SOURCE_DIR}/src/ndlib
)

# Archive groups. GNU ld needs --start-group/--end-group to resolve the
# circular calls between cpu, machine, devices and the debugger. Apple's ld
# does not know those options and already rescans archives until nothing is
# left unresolved, so on macOS the group markers are left out.
if(APPLE)
    set(ND_LINK_GROUP_BEGIN "")
    set(ND_LINK_GROUP_END "")
else()
    set(ND_LINK_GROUP_BEGIN "-Wl,--start-group")
    set(ND_LINK_GROUP_END "-Wl,--end-group")
endif()

# The link is a GROUP: cpu calls into devices and the debugger, devices calls
# back into machine, and machine calls cpu. A single pass over the archives in
# any order leaves some of those unresolved.
target_link_libraries(test_memory_banks PRIVATE
    ${ND_LINK_GROUP_BEGIN} cpu machine devices debugger ndlib ${ND_LINK_GROUP_END} m)

# cpu_types.h #includes the generated cpu_protos.h; force the cpu target (which
# runs mkptypes to emit it) to build first.
add_dependencies(test_memory_banks cpu devices)

add_test(NAME memory_bank_tests COMMAND test_memory_banks)

# devmgr_tick(): a device is called only when it has work, and every I/O delay
# still fires on the call it always fired on. Same group link as above.
add_executable(test_devmgr_tick
    test_devmgr_tick.c
)

target_include_directories(test_devmgr_tick PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${ND100X_SOURCE_DIR}/src
    ${ND100X_SOURCE_DIR}/src/cpu
    ${ND100X_SOURCE_DIR}/src/machine
    ${ND100X_SOURCE_DIR}/src/devices
    ${ND100X_SOURCE_DIR}/src/ndlib
)

target_link_libraries(test_devmgr_tick PRIVATE
    ${ND_LINK_GROUP_BEGIN} cpu machine devices debugger ndlib ${ND_LINK_GROUP_END} m)

add_dependencies(test_devmgr_tick cpu devices)

add_test(NAME devmgr_tick_tests COMMAND test_devmgr_tick)

# The browser build's key backlog: keys pushed in all at once (a paste, a WebSocket
# frame) wait until the terminal's input queue has room, none is lost (BUGS.md T1).
add_executable(test_terminal_backlog
    test_terminal_backlog.c
)

target_include_directories(test_terminal_backlog PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${ND100X_SOURCE_DIR}/src
    ${ND100X_SOURCE_DIR}/src/cpu
    ${ND100X_SOURCE_DIR}/src/machine
    ${ND100X_SOURCE_DIR}/src/devices
    ${ND100X_SOURCE_DIR}/src/ndlib
)

target_link_libraries(test_terminal_backlog PRIVATE
    ${ND_LINK_GROUP_BEGIN} cpu machine devices debugger ndlib ${ND_LINK_GROUP_END} m)

add_dependencies(test_terminal_backlog cpu devices)

add_test(NAME terminal_backlog_tests COMMAND test_terminal_backlog)

# MOVB / MOVBF on fields that start on different byte halves, run through the
# real dispatch table. Linked against the whole emulator for the same reason as
# test_memory_banks: the instruction file reaches the machine and the devices.
add_executable(test_movb
    test_movb.c
)

target_include_directories(test_movb PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${ND100X_SOURCE_DIR}/src
    ${ND100X_SOURCE_DIR}/src/cpu
    ${ND100X_SOURCE_DIR}/src/machine
    ${ND100X_SOURCE_DIR}/src/devices
    ${ND100X_SOURCE_DIR}/src/ndlib
)

target_link_libraries(test_movb PRIVATE
    ${ND_LINK_GROUP_BEGIN} cpu machine devices debugger ndlib ${ND_LINK_GROUP_END} m)

# cpu_types.h #includes the generated cpu_protos.h; force the cpu target (which
# runs mkptypes to emit it) to build first.
add_dependencies(test_movb cpu devices)

add_test(NAME movb_tests COMMAND test_movb)

add_executable(test_rdiv
    test_rdiv.c
)

target_include_directories(test_rdiv PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${ND100X_SOURCE_DIR}/src
    ${ND100X_SOURCE_DIR}/src/cpu
    ${ND100X_SOURCE_DIR}/src/machine
    ${ND100X_SOURCE_DIR}/src/devices
    ${ND100X_SOURCE_DIR}/src/ndlib
)

target_link_libraries(test_rdiv PRIVATE
    ${ND_LINK_GROUP_BEGIN} cpu machine devices debugger ndlib ${ND_LINK_GROUP_END} m)

# cpu_types.h #includes the generated cpu_protos.h; force the cpu target (which
# runs mkptypes to emit it) to build first.
add_dependencies(test_rdiv cpu devices)

add_test(NAME rdiv_tests COMMAND test_rdiv)

add_executable(test_disasm
    test_disasm.c
)

target_include_directories(test_disasm PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${ND100X_SOURCE_DIR}/src
    ${ND100X_SOURCE_DIR}/src/cpu
    ${ND100X_SOURCE_DIR}/src/machine
    ${ND100X_SOURCE_DIR}/src/devices
    ${ND100X_SOURCE_DIR}/src/ndlib
)

target_link_libraries(test_disasm PRIVATE
    ${ND_LINK_GROUP_BEGIN} cpu machine devices debugger ndlib ${ND_LINK_GROUP_END} m)

# cpu_types.h #includes the generated cpu_protos.h; force the cpu target (which
# runs mkptypes to emit it) to build first.
add_dependencies(test_disasm cpu devices)

add_test(NAME disasm_tests COMMAND test_disasm)

add_executable(test_iot_mon
    test_iot_mon.c
)

target_include_directories(test_iot_mon PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${ND100X_SOURCE_DIR}/src
    ${ND100X_SOURCE_DIR}/src/cpu
    ${ND100X_SOURCE_DIR}/src/machine
    ${ND100X_SOURCE_DIR}/src/devices
    ${ND100X_SOURCE_DIR}/src/ndlib
)

target_link_libraries(test_iot_mon PRIVATE
    ${ND_LINK_GROUP_BEGIN} cpu machine devices debugger ndlib ${ND_LINK_GROUP_END} m)

# cpu_types.h #includes the generated cpu_protos.h; force the cpu target (which
# runs mkptypes to emit it) to build first.
add_dependencies(test_iot_mon cpu devices)

add_test(NAME iot_mon_tests COMMAND test_iot_mon)

# ND100X_GUEST_MON_TRACE: the XMSG buffer bytes of MON 200B XFWRI (at the call) and XFREA (at the
# answer) for a program on level 1 under SINTRAN.
add_executable(test_guest_mon_trace
    test_guest_mon_trace.c
)

target_include_directories(test_guest_mon_trace PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${ND100X_SOURCE_DIR}/src
    ${ND100X_SOURCE_DIR}/src/cpu
    ${ND100X_SOURCE_DIR}/src/machine
    ${ND100X_SOURCE_DIR}/src/devices
    ${ND100X_SOURCE_DIR}/src/ndlib
)

target_link_libraries(test_guest_mon_trace PRIVATE
    ${ND_LINK_GROUP_BEGIN} cpu machine devices debugger ndlib ${ND_LINK_GROUP_END} m)

add_dependencies(test_guest_mon_trace cpu devices)

add_test(NAME guest_mon_trace_tests COMMAND test_guest_mon_trace)

# Shell mode: MON through ndmonlib (the library nd100_mon, src/ndmon/nd100x_ndmon.c) on the real CPU loop,
# with the answers SINTRAN III gave the same ND-100 calls; and normal execution, where MON
# traps to level 14. Only when ndmonlib is in the build (top CMakeLists.txt, ND100X_WITH_NDMON).
if(ND100X_WITH_NDMON)
    add_executable(test_ndmon_shell
        test_ndmon_shell.c
    )
    target_include_directories(test_ndmon_shell PRIVATE
        ${ND100X_SOURCE_DIR}/src/ndmon
        ${ND100X_SOURCE_DIR}/src/cpu
        ${ND100X_SOURCE_DIR}/src/machine
        ${ND100X_SOURCE_DIR}/src/devices
        ${ND100X_SOURCE_DIR}/src/ndlib
    )
    target_compile_definitions(test_ndmon_shell PRIVATE ND100X_WITH_NDMON=1)
    target_link_libraries(test_ndmon_shell PRIVATE
        nd100_mon ${ND_LINK_GROUP_BEGIN} cpu machine devices debugger ndlib ${ND_LINK_GROUP_END} mon m)
    add_dependencies(test_ndmon_shell cpu devices)
    add_test(NAME ndmon_shell_tests COMMAND test_ndmon_shell)
    # A program image through ndmonlib's host file calls when the host gives its own file entry
    # (sintranx BUGS S113: a program on an entered disc image).
    add_executable(test_open_image_hf test_open_image_hf.c ${ND100X_SOURCE_DIR}/src/ndlib/ndlib.c)
    target_include_directories(test_open_image_hf PRIVATE
        ${ND100X_SOURCE_DIR}/src/ndlib ${ND100X_SOURCE_DIR}/src/cpu ${ND100X_SOURCE_DIR}/src/machine
        ${ND100X_SOURCE_DIR}/src ${ND100X_BINARY_DIR})
    target_compile_definitions(test_open_image_hf PRIVATE ND100X_WITH_NDMON=1)
    target_link_libraries(test_open_image_hf PRIVATE mon m)
    add_dependencies(test_open_image_hf ndlib)
    add_test(NAME open_image_hf_tests COMMAND test_open_image_hf)
    # The commit a dump names is taken at build time: a new commit gives a new name, and this build's
    # stamp names the commit it was built at (cmake/git_stamp.cmake, src/ndmon nd100_dump_stamp).
    if(PYTHON_EXECUTABLE)
        add_test(NAME dump_commit_stamp COMMAND ${PYTHON_EXECUTABLE} ${ND100X_SOURCE_DIR}/tests/test_git_stamp.py)
        set_tests_properties(dump_commit_stamp PROPERTIES
            TIMEOUT 60
            LABELS "unit"
            ENVIRONMENT "CMAKE_EXE=${CMAKE_COMMAND};STAMP_SCRIPT=${ND100X_SOURCE_DIR}/cmake/git_stamp.cmake;SRC_DIR=${ND100X_SOURCE_DIR};BUILT_STAMP=${ND100X_BINARY_DIR}/src/ndmon/dump_stamp/nd100x_version.h")
    endif()
    # Shell mode comes back to its prompt when a program has ended, with the keys typed ahead.
    # Short runs of the built nd100x; a :PROG needs monitor calls, so only with ndmonlib.
    if(PYTHON_EXECUTABLE AND TARGET nd100x)
        add_test(
            NAME shell_two_programs
            COMMAND ${PYTHON_EXECUTABLE} ${ND100X_SOURCE_DIR}/tests/test_shell_two_programs.py
        )
        set_tests_properties(shell_two_programs PROPERTIES
            TIMEOUT 180
            LABELS "unit"
            ENVIRONMENT "ND100X_EXE=$<TARGET_FILE:nd100x>"
        )
        # The shell's SINTRAN III commands are ndmonlib's.
        add_test(
            NAME shell_commands
            COMMAND ${PYTHON_EXECUTABLE} ${ND100X_SOURCE_DIR}/tests/test_shell_commands.py
        )
        set_tests_properties(shell_commands PROPERTIES
            TIMEOUT 180
            LABELS "unit"
            ENVIRONMENT "ND100X_EXE=$<TARGET_FILE:nd100x>"
        )
        # The boot types of --help are those the parser takes.
        add_test(
            NAME boot_types
            COMMAND ${PYTHON_EXECUTABLE} ${ND100X_SOURCE_DIR}/tests/test_boot_types.py
        )
        set_tests_properties(boot_types PROPERTIES
            TIMEOUT 60
            LABELS "unit"
            ENVIRONMENT "ND100X_EXE=$<TARGET_FILE:nd100x>"
        )
        # The shell's terminal is closed (a real pseudo-terminal; no such thing on Windows).
        if(UNIX)
            add_test(
                NAME shell_hangup
                COMMAND ${PYTHON_EXECUTABLE} ${ND100X_SOURCE_DIR}/tests/test_shell_hangup.py
            )
            set_tests_properties(shell_hangup PROPERTIES
                TIMEOUT 120
                LABELS "unit"
                ENVIRONMENT "ND100X_EXE=$<TARGET_FILE:nd100x>"
            )
            # SIGINT, SIGTERM and SIGABRT, with a pseudo-terminal as the controlling one.
            add_test(
                NAME shell_signal
                COMMAND ${PYTHON_EXECUTABLE} ${ND100X_SOURCE_DIR}/tests/test_shell_signal.py
            )
            set_tests_properties(shell_signal PROPERTIES
                TIMEOUT 300
                LABELS "unit"
                ENVIRONMENT "ND100X_EXE=$<TARGET_FILE:nd100x>"
            )
            # The debugger has the CPU while the shell waits at its prompt for a line (a program
            # RUN-PROGRAM held at its start).
            add_test(
                NAME shell_debugger
                COMMAND ${PYTHON_EXECUTABLE} ${ND100X_SOURCE_DIR}/tests/test_shell_debugger.py
            )
            set_tests_properties(shell_debugger PROPERTIES
                TIMEOUT 120
                LABELS "unit"
                ENVIRONMENT "ND100X_EXE=$<TARGET_FILE:nd100x>"
            )
        endif()
    endif()
endif()

# ND-100 octobus interface card unit tests
#
# device_octobus.c is linked in DIRECTLY with device.c for dev_init, so no
# device manager and no machine are involved - a failure here is the card's.
# The addresses and ident codes are the point: see device_octobus.h for the two
# plausible ident claims that turned out to be wrong.
add_executable(test_octobus
    test_octobus.c
    ${ND100X_SOURCE_DIR}/src/devices/octobus/device_octobus.c
    ${ND100X_SOURCE_DIR}/src/devices/device.c
)

target_include_directories(test_octobus PRIVATE
    ${ND100X_SOURCE_DIR}/src/devices
    ${ND100X_SOURCE_DIR}/src/cpu
    ${ND100X_SOURCE_DIR}/src/machine
    ${ND100X_SOURCE_DIR}/src/ndlib
    ${ND100X_SOURCE_DIR}/src
)

target_link_libraries(test_octobus PRIVATE ${ND_LINK_GROUP_BEGIN} ndlib ${ND_LINK_GROUP_END} m)
add_dependencies(test_octobus cpu devices)

add_test(NAME octobus_tests COMMAND test_octobus)

# The SCSI controller's control word.
#
# device_scsi.c is INCLUDED by the test rather than listed here: the DMA byte
# counters under test are in a file-local struct (see the file header). The NCR
# chip and the SCSI bus ARE linked, because the control word reaches both.
add_executable(test_scsi
    test_scsi.c
    ${ND100X_SOURCE_DIR}/src/devices/scsi/ncr5386.c
    ${ND100X_SOURCE_DIR}/src/devices/scsi/scsi_bus.c
    ${ND100X_SOURCE_DIR}/src/devices/scsi/scsi_device.c
    ${ND100X_SOURCE_DIR}/src/devices/scsi/scsi_hdd.c
    ${ND100X_SOURCE_DIR}/src/devices/scsi/scsi_tape.c
    ${ND100X_SOURCE_DIR}/src/devices/scsi/tape_image.c
    ${ND100X_SOURCE_DIR}/src/devices/scsi/disk_scsi.c
    ${ND100X_SOURCE_DIR}/src/devices/device.c
)

target_include_directories(test_scsi PRIVATE
    ${ND100X_SOURCE_DIR}/src/devices
    ${ND100X_SOURCE_DIR}/src/cpu
    ${ND100X_SOURCE_DIR}/src/machine
    ${ND100X_SOURCE_DIR}/src/ndlib
    ${ND100X_SOURCE_DIR}/src
)

target_link_libraries(test_scsi PRIVATE ${ND_LINK_GROUP_BEGIN} ndlib ${ND_LINK_GROUP_END} m)
add_dependencies(test_scsi cpu devices)

add_test(NAME scsi_tests COMMAND test_scsi)

# The SCSI hard disk target's READ BUFFER and WRITE BUFFER (the former BUGS.md C4).
#
# scsi_hdd.c is INCLUDED by the test so its static command decoder can be
# called directly; it is therefore NOT listed here, or every function in it
# would be defined twice.
add_executable(test_scsi_hdd
    test_scsi_hdd.c
    ${ND100X_SOURCE_DIR}/src/devices/scsi/scsi_bus.c
    ${ND100X_SOURCE_DIR}/src/devices/scsi/scsi_device.c
    ${ND100X_SOURCE_DIR}/src/devices/scsi/disk_scsi.c
)

target_include_directories(test_scsi_hdd PRIVATE
    ${ND100X_SOURCE_DIR}/src/devices
    ${ND100X_SOURCE_DIR}/src/cpu
    ${ND100X_SOURCE_DIR}/src/machine
    ${ND100X_SOURCE_DIR}/src/ndlib
    ${ND100X_SOURCE_DIR}/src
)

target_link_libraries(test_scsi_hdd PRIVATE ${ND_LINK_GROUP_BEGIN} ndlib ${ND_LINK_GROUP_END} m)
add_dependencies(test_scsi_hdd cpu devices)

add_test(NAME scsi_hdd_tests COMMAND test_scsi_hdd)

# The SCSI streamer target (Tandberg TDC 3600) and its SIMH .tap layer.
#
# scsi_tape.c and tape_image.c are INCLUDED by the test so the static command
# decoder and data hooks can be called directly; they are therefore NOT listed
# here.
add_executable(test_scsi_tape
    test_scsi_tape.c
    ${ND100X_SOURCE_DIR}/src/devices/scsi/scsi_bus.c
    ${ND100X_SOURCE_DIR}/src/devices/scsi/scsi_device.c
)

target_include_directories(test_scsi_tape PRIVATE
    ${ND100X_SOURCE_DIR}/src/devices
    ${ND100X_SOURCE_DIR}/src/cpu
    ${ND100X_SOURCE_DIR}/src/machine
    ${ND100X_SOURCE_DIR}/src/ndlib
    ${ND100X_SOURCE_DIR}/src
)

target_link_libraries(test_scsi_tape PRIVATE ${ND_LINK_GROUP_BEGIN} ndlib ${ND_LINK_GROUP_END} m)
add_dependencies(test_scsi_tape cpu devices)

add_test(NAME scsi_tape_tests COMMAND test_scsi_tape)

# The SMD controller's memory address and word count registers: the 10/15 MHz
# card's shared flip-flop and the ND-120 mass storage load's single +7 write.
#
# device_smd.c is INCLUDED by the test rather than listed here, so the
# registers in its file-local data can be checked directly.
add_executable(test_smd
    test_smd.c
    ${ND100X_SOURCE_DIR}/src/devices/smd/disk_smd.c
    ${ND100X_SOURCE_DIR}/src/devices/device.c
)

target_include_directories(test_smd PRIVATE
    ${ND100X_SOURCE_DIR}/src/devices
    ${ND100X_SOURCE_DIR}/src/cpu
    ${ND100X_SOURCE_DIR}/src/machine
    ${ND100X_SOURCE_DIR}/src/ndlib
    ${ND100X_SOURCE_DIR}/src
)

target_link_libraries(test_smd PRIVATE ${ND_LINK_GROUP_BEGIN} ndlib ${ND_LINK_GROUP_END} m)
add_dependencies(test_smd cpu devices)

add_test(NAME smd_tests COMMAND test_smd)

# The SMD controller with several disk units: reads and writes through units
# 0-3 land on the right unit's file, the per-unit seek-complete bits, an empty
# unit, and a pack mounted after the controller first looked at the unit.
# Backing files are temporary files; a real pack is used only when
# ND100X_SMD_TEST_IMAGE names one (set below when the K pack is beside this
# tree - it is not in the repository).
add_executable(test_smd_units
    test_smd_units.c
    ${ND100X_SOURCE_DIR}/src/devices/smd/disk_smd.c
    ${ND100X_SOURCE_DIR}/src/devices/device.c
)

target_include_directories(test_smd_units PRIVATE
    ${ND100X_SOURCE_DIR}/src/devices
    ${ND100X_SOURCE_DIR}/src/cpu
    ${ND100X_SOURCE_DIR}/src/machine
    ${ND100X_SOURCE_DIR}/src/ndlib
    ${ND100X_SOURCE_DIR}/src
)

target_link_libraries(test_smd_units PRIVATE ${ND_LINK_GROUP_BEGIN} ndlib ${ND_LINK_GROUP_END} m)
add_dependencies(test_smd_units cpu devices)

add_test(NAME smd_units_tests COMMAND test_smd_units)
if(EXISTS ${ND100X_SOURCE_DIR}/BIGDISK0-K-100.IMG)
    set_tests_properties(smd_units_tests PROPERTIES
        ENVIRONMENT "ND100X_SMD_TEST_IMAGE=${ND100X_SOURCE_DIR}/BIGDISK0-K-100.IMG")
endif()

# The MFbus bridge: the ND-100 / ND-5000 shared-memory join.
#
# Only when the ND-500 is built - the bridge compiles to nothing otherwise. Uses
# the SAME group link as test_memory_banks, for the same reason: cpu, devices,
# machine and the debugger call into each other.
if(ND100X_WITH_ND500)
    add_executable(test_mfbus_bridge
        test_mfbus_bridge.c
        ${ND100X_SOURCE_DIR}/src/cpu/cpu_mms.c
        # The octobus card, so the test can drive a real card on the real fabric.
        ${ND100X_SOURCE_DIR}/src/devices/octobus/device_octobus.c
        # The config-to-machine mapping, which is the path a user actually takes.
        ${ND100X_SOURCE_DIR}/src/machine/mfbus_config.c
        ${ND100X_SOURCE_DIR}/src/machine/machine_config.c
    )

    target_compile_definitions(test_mfbus_bridge PRIVATE ND100X_WITH_ND500=1)

    target_include_directories(test_mfbus_bridge PRIVATE
        ${ND100X_SOURCE_DIR}/src
        ${ND100X_SOURCE_DIR}/src/cpu
        ${ND100X_SOURCE_DIR}/src/machine
        ${ND100X_SOURCE_DIR}/src/devices
        ${ND100X_SOURCE_DIR}/src/ndlib
    )

    target_link_libraries(test_mfbus_bridge PRIVATE
        ${ND_LINK_GROUP_BEGIN} cpu machine devices debugger ndlib ${ND_LINK_GROUP_END}
        nd500::ndbus nd500::machine nd500::cpu m)

    add_dependencies(test_mfbus_bridge cpu devices machine_protos_gen)

    add_test(NAME mfbus_bridge_tests COMMAND test_mfbus_bridge)
endif()

# ---------------------------------------------------------------------------
# Ethernet II controller port (68000 card run by Musashi)
if(ND100X_ENABLE_ETHERNET)
    add_subdirectory(ethernet)
endif()

# QPC tick-to-nanosecond conversion regression (src/ndlib/qpc_time.h)
#
# Header-only pure arithmetic, so it runs on every host, not just Windows.
# Guards the 64-bit overflow that stopped the wall-clock RTC every 1844.67 s
# on Windows (bug report 16-OCT-2026).
add_executable(test_qpc_time
    test_qpc_time.c
)

target_include_directories(test_qpc_time PRIVATE
    ${ND100X_SOURCE_DIR}/src/ndlib
)

add_test(NAME qpc_time_tests COMMAND test_qpc_time)

# The ND-110/ND-120 instruction group replayed from the micro code vectors in tests/vectors
# (written by the ND100MicroCpu micro code CPU; copies, never edited here). Runs every case
# through the real dispatch table and compares registers and memory afterwards.
add_executable(test_nd110_vectors
    test_nd110_vectors.c
)

target_include_directories(test_nd110_vectors PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${ND100X_SOURCE_DIR}/src
    ${ND100X_SOURCE_DIR}/src/cpu
    ${ND100X_SOURCE_DIR}/src/machine
    ${ND100X_SOURCE_DIR}/src/devices
    ${ND100X_SOURCE_DIR}/src/ndlib
)

target_compile_definitions(test_nd110_vectors PRIVATE
    VECTOR_DIR="${CMAKE_CURRENT_SOURCE_DIR}/vectors")

target_link_libraries(test_nd110_vectors PRIVATE
    ${ND_LINK_GROUP_BEGIN} cpu machine devices debugger ndlib ${ND_LINK_GROUP_END} m)

add_dependencies(test_nd110_vectors cpu devices)

add_test(NAME nd110_vector_tests COMMAND test_nd110_vectors)

# The CPU trace ring as the debugger reads it (DAP setCpuTracing / getCpuTraceRing):
# a short loop through the real cpu_run(), read back with cpu_ring_snapshot().
add_executable(test_cpu_ring
    test_cpu_ring.c
)

target_include_directories(test_cpu_ring PRIVATE
    /src
    /src/cpu
    /src/machine
    /src/devices
    /src/ndlib
)

# A link GROUP as test_memory_banks (the libraries call each other), and
# cjson_objects as the nd100x target links it: floppydb.c in ndlib calls cJSON.
target_link_libraries(test_cpu_ring PRIVATE
    ${ND_LINK_GROUP_BEGIN} cpu machine devices debugger ndlib ${ND_LINK_GROUP_END}
    cjson_objects m)

add_dependencies(test_cpu_ring cpu devices)

add_test(NAME cpu_ring_tests COMMAND test_cpu_ring)

# ND100X_GUEST_MON_DUMP and ND100X_GUEST_MON_DUMP_NTH (the memory dump at the n-th
# matching MON call); the real cpu_run() with a MON handler, as --shell.
add_executable(test_guest_mon_dump
    test_guest_mon_dump.c
)

target_include_directories(test_guest_mon_dump PRIVATE
    ${ND100X_SOURCE_DIR}/src
    ${ND100X_SOURCE_DIR}/src/cpu
    ${ND100X_SOURCE_DIR}/src/machine
    ${ND100X_SOURCE_DIR}/src/devices
    ${ND100X_SOURCE_DIR}/src/ndlib
)

target_link_libraries(test_guest_mon_dump PRIVATE
    ${ND_LINK_GROUP_BEGIN} cpu machine devices debugger ndlib ${ND_LINK_GROUP_END}
    cjson_objects m)

add_dependencies(test_guest_mon_dump cpu devices)

add_test(NAME guest_mon_dump_tests COMMAND test_guest_mon_dump)

# The float instruction log ([runtime] trace_float): one line per float instruction,
# with operands, result and status bits; the real cpu_run().
add_executable(test_float_trace
    test_float_trace.c
)

target_include_directories(test_float_trace PRIVATE
    ${ND100X_SOURCE_DIR}/src
    ${ND100X_SOURCE_DIR}/src/cpu
    ${ND100X_SOURCE_DIR}/src/machine
    ${ND100X_SOURCE_DIR}/src/devices
    ${ND100X_SOURCE_DIR}/src/ndlib
)

target_link_libraries(test_float_trace PRIVATE
    ${ND_LINK_GROUP_BEGIN} cpu machine devices debugger ndlib ${ND_LINK_GROUP_END}
    cjson_objects m)

add_dependencies(test_float_trace cpu devices)

add_test(NAME float_trace_tests COMMAND test_float_trace)

# The code this test drives (the DAP step and breakpoint logic in debugger.c) is
# built only with the debugger and libdap: debugger.c is empty without
# WITH_DEBUGGER, and the top CMakeLists.txt turns the debugger off on Windows.
if(DEBUGGER_ENABLED AND TARGET dap_objects)
    # Breakpoints and single steps that belong to one program (level and PCR), and the
    # breakpoint on the first instruction a level runs after a switch; the real cpu_run().
    add_executable(test_bkpt_context
        test_bkpt_context.c
    )

    target_include_directories(test_bkpt_context PRIVATE
        /src
        /src/cpu
        /src/machine
        /src/devices
        /src/ndlib
        ${ND100X_SOURCE_DIR}/src/debugger
        ${ND100X_SOURCE_DIR}/external/libdap/libdap/include
        ${ND100X_SOURCE_DIR}/external/libsymbols/include
    )

    # A link GROUP as test_memory_banks (the libraries call each other), and
    # cjson_objects as the nd100x target links it: floppydb.c in ndlib calls cJSON.
    target_link_libraries(test_bkpt_context PRIVATE
        ${ND_LINK_GROUP_BEGIN} cpu machine devices debugger ndlib ${ND_LINK_GROUP_END}
        cjson_objects m)

    add_dependencies(test_bkpt_context cpu devices)

    add_test(NAME bkpt_context_tests COMMAND test_bkpt_context)

    # What the debugger keeps in the CPU: whose turn it is, the open calls, the hit conditions.
    add_executable(test_debug_calls
        test_debug_calls.c
    )
    target_include_directories(test_debug_calls PRIVATE
        ${ND100X_SOURCE_DIR}/src
        ${ND100X_SOURCE_DIR}/src/cpu
        ${ND100X_SOURCE_DIR}/src/ndlib
    )
    target_link_libraries(test_debug_calls PRIVATE
        ${ND_LINK_GROUP_BEGIN} cpu machine devices debugger ndlib ${ND_LINK_GROUP_END}
        cjson_objects m)
    add_dependencies(test_debug_calls cpu devices)
    add_test(NAME debug_calls_tests COMMAND test_debug_calls)
endif()

# The GLOBAL lines of a .srcmap (a variable at a fixed address; libsymbols, srcmap_debug.c).
if(TARGET symbols_objects)
    add_executable(test_srcmap_globals
        test_srcmap_globals.c
    )
    target_include_directories(test_srcmap_globals PRIVATE
        ${ND100X_SOURCE_DIR}/external/libsymbols/include
    )
    target_link_libraries(test_srcmap_globals PRIVATE symbols_objects)
    add_test(NAME srcmap_globals_tests COMMAND test_srcmap_globals)
endif()

# IDENT with no device: A is 0 (TPE-MON) and the IOX error is raised.
add_executable(test_ident
    test_ident.c
)

target_include_directories(test_ident PRIVATE
    /src
    /src/cpu
    /src/machine
    /src/devices
    /src/ndlib
)

# A link GROUP as test_memory_banks (the libraries call each other), and
# cjson_objects as the nd100x target links it: floppydb.c in ndlib calls cJSON.
target_link_libraries(test_ident PRIVATE
    ${ND_LINK_GROUP_BEGIN} cpu machine devices debugger ndlib ${ND_LINK_GROUP_END}
    cjson_objects m)

add_dependencies(test_ident cpu devices)

add_test(NAME ident_tests COMMAND test_ident)

# nd100_run linked from a parent project, the debugger off, with no link group (sintranx's
# use): configures and builds tests/link_subproject in a build folder of its own, then runs it.
# A full build of nd100x, ndmonlib and nd500x, so it takes a while.
if(NOT PLATFORM_WINDOWS AND NOT BUILD_WASM AND EXISTS ${ND100X_SOURCE_DIR}/external/ndmonlib/CMakeLists.txt)
    set(_lsp_bin ${CMAKE_CURRENT_BINARY_DIR}/link_subproject)
    add_test(NAME link_subproject
        COMMAND sh -c "${CMAKE_COMMAND} -S ${CMAKE_CURRENT_SOURCE_DIR}/link_subproject -B ${_lsp_bin} -DND100X_DIR=${ND100X_SOURCE_DIR} -DND100X_ND500X_DIR=${ND100X_ND500X_DIR} > ${_lsp_bin}.log 2>&1 && ${CMAKE_COMMAND} --build ${_lsp_bin} --target link_subproject -j4 >> ${_lsp_bin}.log 2>&1 && ${_lsp_bin}/link_subproject || { tail -40 ${_lsp_bin}.log; exit 1; }")
    set_tests_properties(link_subproject PROPERTIES
        PASS_REGULAR_EXPRESSION "link_subproject: linked and started"
        TIMEOUT 900)
    # The same with the debugger on: nd100_run links alone (CpuDebuggerHooks, cpu_types.h).
    set(_lspd_bin ${CMAKE_CURRENT_BINARY_DIR}/link_subproject_debugger)
    add_test(NAME link_subproject_debugger
        COMMAND sh -c "${CMAKE_COMMAND} -S ${CMAKE_CURRENT_SOURCE_DIR}/link_subproject -B ${_lspd_bin} -DLSP_DEBUGGER=ON -DND100X_DIR=${ND100X_SOURCE_DIR} -DND100X_ND500X_DIR=${ND100X_ND500X_DIR} > ${_lspd_bin}.log 2>&1 && ${CMAKE_COMMAND} --build ${_lspd_bin} --target link_subproject -j4 >> ${_lspd_bin}.log 2>&1 && ${_lspd_bin}/link_subproject || { tail -40 ${_lspd_bin}.log; exit 1; }")
    set_tests_properties(link_subproject_debugger PROPERTIES
        PASS_REGULAR_EXPRESSION "link_subproject: linked and started"
        TIMEOUT 900)
    # Several ND-100 programs at a time (ND100X_CPU_LOCAL), with the compiler and linker flags of this build.
    set(_rmany_bin ${CMAKE_CURRENT_BINARY_DIR}/run_many)
    add_test(NAME run_many
        COMMAND sh -c "${CMAKE_COMMAND} -S ${CMAKE_CURRENT_SOURCE_DIR}/run_many -B ${_rmany_bin} -DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE} -DCMAKE_C_FLAGS='${CMAKE_C_FLAGS}' -DCMAKE_EXE_LINKER_FLAGS='${CMAKE_EXE_LINKER_FLAGS}' -DND100X_DIR=${ND100X_SOURCE_DIR} -DND100X_ND500X_DIR=${ND100X_ND500X_DIR} > ${_rmany_bin}.log 2>&1 && ${CMAKE_COMMAND} --build ${_rmany_bin} --target test_run_many -j4 >> ${_rmany_bin}.log 2>&1 || { tail -40 ${_rmany_bin}.log; exit 1; }; ${_rmany_bin}/test_run_many")
    set_tests_properties(run_many PROPERTIES TIMEOUT 900)
    if(DEBUGGER_ENABLED AND TARGET dap_objects)
        # The same with a debugger on one of two programs.
        set(_rmanyd_bin ${CMAKE_CURRENT_BINARY_DIR}/run_many_debugger)
        add_test(NAME run_many_debugger
            COMMAND sh -c "${CMAKE_COMMAND} -S ${CMAKE_CURRENT_SOURCE_DIR}/run_many -B ${_rmanyd_bin} -DRUN_MANY_DEBUGGER=ON -DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE} -DCMAKE_C_FLAGS='${CMAKE_C_FLAGS}' -DCMAKE_EXE_LINKER_FLAGS='${CMAKE_EXE_LINKER_FLAGS}' -DND100X_DIR=${ND100X_SOURCE_DIR} -DND100X_ND500X_DIR=${ND100X_ND500X_DIR} > ${_rmanyd_bin}.log 2>&1 && ${CMAKE_COMMAND} --build ${_rmanyd_bin} --target test_run_many -j4 >> ${_rmanyd_bin}.log 2>&1 || { tail -40 ${_rmanyd_bin}.log; exit 1; }; ${_rmanyd_bin}/test_run_many")
        set_tests_properties(run_many_debugger PROPERTIES TIMEOUT 900)
    endif()
endif()

# Terminal card carrier-missing unit tests
#
# device_terminal.c is linked in DIRECTLY together with fake Device_* infrastructure
# provided by test_terminal_carrier.c, so the card registers are exercised without
# the machine.
add_executable(test_terminal_carrier
    test_terminal_carrier.c
    ${ND100X_SOURCE_DIR}/src/devices/terminal/device_terminal.c
)

target_include_directories(test_terminal_carrier PRIVATE
    ${ND100X_SOURCE_DIR}/src/devices/terminal
    ${ND100X_SOURCE_DIR}/src/devices
    ${ND100X_SOURCE_DIR}/src/ndlib
    ${ND100X_SOURCE_DIR}/src/cpu
)

target_link_libraries(test_terminal_carrier PRIVATE m)

add_dependencies(test_terminal_carrier devices)

add_test(NAME terminal_carrier_tests COMMAND test_terminal_carrier)

# Console input trace unit tests (BUGS.md D5): the R line for a CPU read of the input data
# register and the I line for a write of the input control register. Same fakes as
# test_terminal_carrier.c. POSIX only: the test makes its trace file with mkstemp and sets the
# variable with setenv, which MinGW does not have; the trace code itself is the same on Windows.
if(NOT WIN32)
add_executable(test_terminal_trace
    test_terminal_trace.c
    ${ND100X_SOURCE_DIR}/src/devices/terminal/device_terminal.c
)

target_include_directories(test_terminal_trace PRIVATE
    ${ND100X_SOURCE_DIR}/src/devices/terminal
    ${ND100X_SOURCE_DIR}/src/devices
    ${ND100X_SOURCE_DIR}/src/ndlib
    ${ND100X_SOURCE_DIR}/src/cpu
)

target_link_libraries(test_terminal_trace PRIVATE m)

add_dependencies(test_terminal_trace devices)

add_test(NAME terminal_trace_tests COMMAND test_terminal_trace)

# The input queue filled on one thread (telnet, DAP) and emptied on another (the CPU).
add_executable(test_terminal_queue_threads
    test_terminal_queue_threads.c
    ${ND100X_SOURCE_DIR}/src/devices/terminal/device_terminal.c
)
target_include_directories(test_terminal_queue_threads PRIVATE
    ${ND100X_SOURCE_DIR}/src/devices/terminal
    ${ND100X_SOURCE_DIR}/src/devices
    ${ND100X_SOURCE_DIR}/src/ndlib
    ${ND100X_SOURCE_DIR}/src/cpu
)
find_package(Threads REQUIRED)
target_link_libraries(test_terminal_queue_threads PRIVATE m Threads::Threads)
add_dependencies(test_terminal_queue_threads devices)
add_test(NAME terminal_queue_threads COMMAND test_terminal_queue_threads)
set_tests_properties(terminal_queue_threads PROPERTIES TIMEOUT 90)
endif()
