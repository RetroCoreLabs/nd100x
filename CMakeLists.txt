cmake_minimum_required(VERSION 3.14)

# Prevent in-source builds to protect the existing Makefile
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_CURRENT_BINARY_DIR)
    message(FATAL_ERROR
        "In-source builds are not allowed!\n"
        "This would overwrite the existing Makefile in the root folder.\n"
        "Please create a build directory and run cmake from there:\n"
        "  mkdir -p build && cd build && cmake ..\n"
        "To remove files created by an attempted in-source build, run:\n"
        "  rm -rf CMakeCache.txt CMakeFiles/\n"
    )
endif()

project(nd100x VERSION 1.0.22 DESCRIPTION "ND100X Emulator" LANGUAGES C CXX)

# nd100x's own source and build roots. Every CMake file of nd100x uses these, never
# CMAKE_SOURCE_DIR / CMAKE_BINARY_DIR: when a parent project (sintranx) add_subdirectory()s
# nd100x, those two name the PARENT's tree. PROJECT_SOURCE_DIR cannot be used in the
# subdirectories either, since src/cpu, src/machine and others call project() of their own.
set(ND100X_SOURCE_DIR ${CMAKE_CURRENT_SOURCE_DIR})
set(ND100X_BINARY_DIR ${CMAKE_CURRENT_BINARY_DIR})

# Built inside a parent project: only the libraries (no nd100x / nd100wasm front end, no
# tests). Standalone: everything.
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    set(ND100X_LIBRARIES_ONLY_DEFAULT OFF)
else()
    set(ND100X_LIBRARIES_ONLY_DEFAULT ON)
endif()
option(ND100X_LIBRARIES_ONLY "Build the nd100x libraries only: no front end, no tests"
    ${ND100X_LIBRARIES_ONLY_DEFAULT})

# Options
option(BUILD_DAP_TOOLS "Build libdap test tools" OFF)
option(BUILD_WASM "Build for WebAssembly using Emscripten" OFF)
option(BUILD_RISCV "Build for RISC-V Linux using gcc-riscv64-unknown-linux-musl" OFF)
option(DEBUGGER_ENABLED "Enable debugger support" ON)
# Several ND-100 CPUs in one process, one to a thread (cpu_types.h, docs/RUN-PROGRAM-LIBRARY.md): for a
# host that runs programs, as sintranx. The libraries only, without the debugger and without devices.
option(ND100X_CPU_LOCAL "As many ND-100 CPUs as the host makes, instead of one in the process" OFF)

# Platform detection
# WIN32 is set by CMake on all Windows builds (MSVC, MinGW, w64devkit, MSYS2)
# so use it in addition to CMAKE_SYSTEM_NAME for reliability.
if(WIN32)
    set(PLATFORM_WINDOWS TRUE)
    message(STATUS "Building for Windows")
    # printf, snprintf, vsnprintf ... are MinGW's own C99 ones, not msvcrt.dll's, which knows no
    # %zu, %lld or %hhu. Set before every add_subdirectory, so it reaches every target.
    # src/ndlib/nd_printf.h ND_PRINTF_FUNC checks formats against this printf.
    add_compile_definitions(__USE_MINGW_ANSI_STDIO=1)
    # Force-disable the debugger on Windows until libdap and libsymbols have
    # their own Windows ports — without those backends the debugger module
    # has no implementation to call into. Removing this override will work
    # the moment both submodules compile on Windows.
    if(DEBUGGER_ENABLED)
        message(STATUS "DEBUGGER_ENABLED overridden to OFF on Windows "
                       "(libdap/libsymbols not ported yet)")
    endif()
    set(DEBUGGER_ENABLED OFF CACHE BOOL "Enable debugger support" FORCE)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    if(BUILD_RISCV OR CMAKE_SYSTEM_PROCESSOR STREQUAL "riscv64")
        set(PLATFORM_RISCV TRUE)
        set(DEBUGGER_ENABLED FALSE)
        message(STATUS "Building for RISC-V Linux")
    else()
        set(PLATFORM_LINUX TRUE)
        message(STATUS "Building for Linux")
    endif()
elseif(APPLE)
    set(PLATFORM_MACOS TRUE)
    message(STATUS "Building for macOS")
elseif(CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    set(PLATFORM_WASM TRUE)
    message(STATUS "Building for WebAssembly")

    if(BUILD_WASM OR EMSCRIPTEN)
        message(STATUS "Configuring for WebAssembly (WASM) using Emscripten")
    endif()
else()
    message(WARNING "Unsupported platform: ${CMAKE_SYSTEM_NAME}")
endif()

# Add cJSON as an object library first. A parent project (sintranx, through its ndmonlib)
# may already have a cjson_objects target; then that one is used, as ndmonlib and nd500x do.
if(NOT TARGET cjson_objects AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/external/cJSON")
    add_library(cjson_objects OBJECT
        external/cJSON/cJSON.c
    )
    target_include_directories(cjson_objects PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/external/cJSON
    )

    # The header ships as a bare cJSON.h, but callers include it as
    # <cjson/cJSON.h> - that is the path the distro packages install, and it is
    # what nd500x's src/machine/memory_map.c:40 and libdap both write.
    # So stage a cjson/ directory and export it from the target itself.
    #
    # THIS USED TO LIVE INSIDE if(DEBUGGER_ENABLED), which is why the WASM build
    # broke the moment nd500x was linked in: `make wasm` passes
    # -DDEBUGGER_ENABLED=OFF, the cjson/ directory was never created, and
    # memory_map.c died with "cjson/cJSON.h file not found" at 99% of the build.
    # It has nothing to do with the debugger - anything that links cjson_objects
    # needs it, so it belongs with the target.
    file(MAKE_DIRECTORY ${ND100X_BINARY_DIR}/include/cjson)
    configure_file(
        ${CMAKE_CURRENT_SOURCE_DIR}/external/cJSON/cJSON.h
        ${ND100X_BINARY_DIR}/include/cjson/cJSON.h
        COPYONLY
    )
    target_include_directories(cjson_objects PUBLIC ${ND100X_BINARY_DIR}/include)

    message(STATUS "cJSON library support enabled")
endif()

# Find required packages for menu functionality.
#
# - WASM / RISC-V: no menu, skip entirely.
# - Linux / BSD / macOS: CURL + ncurses are required (menu is built, URL image
#   loads work through the system libcurl).
# - Windows: no CURL lookup at all; download.c uses WinHTTP. ncurses is not
#   looked up — the F12 floppy-DB menu is not ported to Windows yet and is
#   compiled out via NEED_MENU in src/frontend/nd100x/CMakeLists.txt.
if(NOT (PLATFORM_WASM OR BUILD_WASM OR PLATFORM_RISCV OR BUILD_RISCV))
    if(PLATFORM_WINDOWS)
        # Windows: download.c uses WinHTTP (winhttp.dll, part of every Windows),
        # which also validates TLS against the Windows certificate store. No
        # libcurl, no CA bundle, nothing staged next to the exe. HAVE_CURL is
        # deliberately NOT defined here; src/ndlib/CMakeLists.txt links winhttp.
        message(STATUS "HTTP client on Windows: WinHTTP (no libcurl)")
        message(STATUS "Curses lookup skipped on Windows (F12 menu disabled).")
    else()
        find_package(CURL REQUIRED)
        message(STATUS "CURL library found: ${CURL_FOUND}")
        add_definitions(-DHAVE_CURL)

        find_package(Curses REQUIRED)
        message(STATUS "Curses library found: ${CURSES_FOUND}")
    endif()
endif()

# Handle RISC-V specific configuration
if(PLATFORM_RISCV)
    message(STATUS "Using RISC-V cross-compiler: ${CMAKE_C_COMPILER}")
    
    # For RISC-V, disable DAP client tools but keep DAP support
    # Setting this to OFF to prevent building dap_debugger and dap_mock_server
    set(BUILD_DAP_TOOLS OFF CACHE BOOL "Disable DAP client tools for RISC-V" FORCE)
    set(ENABLE_CJSON_TEST OFF CACHE BOOL "Disable cJSON tests for RISC-V" FORCE)
    
    # Force static libraries for RISC-V builds
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "Build static libraries" FORCE)
    
    # Add special linker flags for RISC-V
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -static-libgcc")
    
    # Add include path for cJSON for RISC-V builds
    include_directories(${ND100X_SOURCE_DIR}/external/cJSON)
    add_definitions(-DCJSON_INCLUDE_PATH="${ND100X_SOURCE_DIR}/external/cJSON")
endif()

if(ND100X_CPU_LOCAL)
    if(NOT ND100X_LIBRARIES_ONLY)
        message(FATAL_ERROR "ND100X_CPU_LOCAL: the front ends have one machine; give -DND100X_LIBRARIES_ONLY=ON")
    endif()
    add_definitions(-DND100X_CPU_LOCAL) # and for the parent project: src/ndlib/CMakeLists.txt
endif()

# Handle debugger configuration
if(DEBUGGER_ENABLED)
    add_definitions(-DWITH_DEBUGGER )
    message(STATUS "Enabling debugger support with WITH_DEBUGGER flag")
    
    # Create a directory structure for cjson headers
    file(MAKE_DIRECTORY ${ND100X_BINARY_DIR}/include/cjson)
    
    # Copy cJSON.h to the expected location
    configure_file(
        ${ND100X_SOURCE_DIR}/external/cJSON/cJSON.h
        ${ND100X_BINARY_DIR}/include/cjson/cJSON.h
        COPYONLY
    )
    
    # Add this to the include path
    include_directories(${ND100X_BINARY_DIR}/include)
    
    # Add libdap if it exists. Skipped on WASM (no sockets/pthreads in the
    # browser) and on Windows (libdap's source uses POSIX-only <sys/socket.h>
    # / <netdb.h> and needs its own Windows port — same story as libsymbols).
    # When skipped, the debugger module compiles its stub implementations.
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/external/libdap/CMakeLists.txt"
       AND NOT PLATFORM_WASM AND NOT PLATFORM_WINDOWS)
        set(BUILD_DAP_TEST_TOOLS ${BUILD_DAP_TOOLS} CACHE BOOL "Build libdap test tools" FORCE)
        add_subdirectory(external/libdap EXCLUDE_FROM_ALL)
        if(TARGET dap_objects)
            target_link_libraries(dap_objects PRIVATE cjson_objects)
        endif()
        message(STATUS "DAP library support enabled (only for Linux/Windows builds)")
    elseif(PLATFORM_WINDOWS)
        message(STATUS "libdap skipped on Windows (port pending — DAP debugger unavailable)")
    endif()
else()    
    message(STATUS "Debugger support disabled")
endif()

# Add libsymbols if it exists - always include this for a.out support.
# Excluded on Windows: libsymbols' source uses POSIX-only constructs
# (strndup, DATA_START_SPLIT_ID derived from system a.out.h) that need a
# separate port. Without it, .aout boot is unavailable on Windows; bp/bpun/
# floppy/smd boot types still work.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/external/libsymbols/CMakeLists.txt"
   AND NOT PLATFORM_WINDOWS)
    add_subdirectory(external/libsymbols EXCLUDE_FROM_ALL)
    message(STATUS "Symbol library support enabled")
elseif(PLATFORM_WINDOWS)
    message(STATUS "libsymbols skipped on Windows (port pending — .aout boot unavailable)")
endif()

# Output directories
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${ND100X_BINARY_DIR}/lib)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${ND100X_BINARY_DIR}/lib)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${ND100X_BINARY_DIR}/bin)

# Build mkptypes tool first before we need it.
#
# A Windows configure copies mkptypes.exe onto the extension-less name
# `mkptypes` (see the WIN32 block below). That PE file is then newer than
# mkptypes.c, so a later build on Linux in the same working tree sees the tool
# as up to date, leaves the Windows binary in place, and every prototype
# generation step dies with "Exec format error". Force the rebuild on
# non-Windows so `mkptypes` is always a native binary here; it is one small C
# file, so the cost is a fraction of a second.
message(STATUS "Building mkptypes tool...")
if(WIN32)
    set(MKPTYPES_MAKE_ARGS)
else()
    set(MKPTYPES_MAKE_ARGS -B)
endif()
# CC=gcc on the make command line: under emcmake this process inherits
# CC=<emsdk>/emcc from the environment, so without it the tool is built as
# JavaScript over the native binary and every prototype step then fails with
# "Permission denied". A command-line CC overrides the environment one. Same
# line in nd500x (decided by Ronny 18-SEP-2026 for both repos).
execute_process(
    COMMAND make ${MKPTYPES_MAKE_ARGS} CC=gcc -C ${ND100X_SOURCE_DIR}/tools/mkptypes
    RESULT_VARIABLE MKTYPES_RESULT
)
if(NOT MKTYPES_RESULT EQUAL 0)
    message(FATAL_ERROR "Failed to build mkptypes tool. Error: ${MKTYPES_RESULT}")
endif()

# On Windows, the Makefile emits mkptypes.exe, but every downstream
# CMakeLists references the tool as `${ND100X_SOURCE_DIR}/tools/mkptypes/mkptypes`
# (no extension). Copy the binary to the extension-less name so those 30+
# existing references keep working. Windows' CreateProcess will execute a
# valid PE file regardless of whether its name ends in .exe.
if(WIN32)
    execute_process(
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${ND100X_SOURCE_DIR}/tools/mkptypes/mkptypes.exe
            ${ND100X_SOURCE_DIR}/tools/mkptypes/mkptypes
        RESULT_VARIABLE MKTYPES_COPY_RESULT
    )
    if(NOT MKTYPES_COPY_RESULT EQUAL 0)
        message(FATAL_ERROR "Failed to copy mkptypes.exe -> mkptypes")
    endif()
endif()

# House C standard (language level + warning set) for the project's own targets
include(${ND100X_SOURCE_DIR}/cmake/house_standard.cmake)

# Add subdirectories in the correct order for header generation
add_subdirectory(src/ndlib)
add_subdirectory(src/machine)
add_subdirectory(src/cpu)
add_subdirectory(src/devices)
add_subdirectory(src/debugger)

# Cross-module generated-header dependencies.
#
# cpu.c #includes machine/machine_protos.h, so the cpu library needs the
# machine protos generated first. On Ninja with Windows, this dep plus the
# fact that machine PUBLIC-links cpu used to create a cycle — that's why
# machine's CMakeLists wraps the generator in a custom_target rather than
# listing machine_protos.h as a library source.
if(TARGET cpu AND TARGET machine_protos_gen)
    add_dependencies(cpu machine_protos_gen)
endif()

# ndmonlib (external/ndmonlib): SINTRAN III monitor calls for the SHELL MODE only.
#
# `nd100x --shell` / `--monitor` runs an ND-100 program with no SINTRAN, and its MON
# instructions are answered by ndmonlib (src/frontend/nd100x/nd100x_ndmon.c). In normal
# execution MON traps to level 14 for SINTRAN and ndmonlib is never called.
#
# Silent when absent, like the ND-500 above: without the checkout the build is the same,
# and a MON in shell mode stops the program and says that ndmonlib is not built in.
# Not for the browser build (nd100wasm has no shell mode).
set(ND100X_WITH_NDMON OFF)
if(NOT BUILD_WASM AND TARGET mon)
    # The parent build already has ndmonlib (sintranx): use that one, so one ndmonlib is
    # linked and one SINTRAN state exists in the process (docs/RUN-PROGRAM-LIBRARY.md).
    set(ND100X_WITH_NDMON ON)
    message(STATUS "ndmonlib: using the parent build's mon target")
elseif(NOT BUILD_WASM AND EXISTS "${CMAKE_CURRENT_LIST_DIR}/external/ndmonlib/CMakeLists.txt")
    set(NDMONLIB_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    add_subdirectory(external/ndmonlib ${ND100X_BINARY_DIR}/ndmonlib EXCLUDE_FROM_ALL)
    set(ND100X_WITH_NDMON ON)
    message(STATUS "ndmonlib ENABLED for the shell mode (external/ndmonlib)")
else()
    message(STATUS "ndmonlib not built: external/ndmonlib not checked out "
                   "(git submodule update --init external/ndmonlib); "
                   "MON in shell mode stops the program")
endif()
if(ND100X_WITH_NDMON)
    target_link_libraries(ndlib PUBLIC mon) # mon_host_open (load_bpun.c, load_prog.c)
    target_compile_definitions(ndlib PRIVATE ND100X_WITH_NDMON=1)
endif()

# ---------------------------------------------------------------------------
# The ND-500, optionally, as a library inside this build.
#
# WHY IN-PROCESS AND NOT A SECOND MODULE. An ND-100 + ND-500 machine has SHARED
# MEMORY (MPM5): the ND-500 reads and writes the ND-100's memory directly.
# In a browser that means one WebAssembly.Memory, and a Module owns its memory,
# so the two CPUs have to live in ONE module. Loading nd500wasm.js next to
# nd100wasm.js cannot express the hardware.
#
# OPT-IN, AND SILENT WHEN ABSENT. nd500x is a separate repository - and with
# its ndmonlib submodule a private one - so a missing checkout must not break
# anybody's build. No directory, no ND-500, everything else identical.
#
# ND500X_WITH_NDMON=OFF is deliberate and is the configuration nd500x documents
# for exactly this: nd500_cpu + nd500_machine with no ndmonlib, which still
# boots NDIX (NDIX needs only MON 600, served by nd500_fecall.c). SINTRAN DOM
# programs are what that leaves out, and those are not what the browser runs.
# WHERE nd500x COMES FROM, AND WHY THE SIBLING CHECKOUT STILL WINS.
#
# nd500x is now a submodule at external/nd500x, so a fresh clone plus
# `git submodule update --init external/nd500x` builds the ND-500 with no
# machine-specific path anywhere.
#
# The DEFAULT is still the sibling checkout ../nd500x when one exists, and that
# is deliberate: this repository is developed alongside a working nd500x tree,
# and silently building the submodule's pinned commit instead would compile code
# that is several changes behind the one being worked on - without saying so.
# That failure does not error, it just answers a different question.
#
# So: sibling if present, submodule otherwise, and ND100X_ND500X_DIR overrides
# both. The chosen path is printed below, so which one is in use is never a
# guess.
if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/../nd500x/CMakeLists.txt")
    set(ND100X_ND500X_DEFAULT "${CMAKE_CURRENT_LIST_DIR}/../nd500x")
else()
    set(ND100X_ND500X_DEFAULT "${CMAKE_CURRENT_LIST_DIR}/external/nd500x")
endif()

set(ND100X_ND500X_DIR "${ND100X_ND500X_DEFAULT}"
    CACHE PATH "Path to the nd500x checkout (empty or missing = no ND-500)")

# RISC-V: OFF by default. The Milk-V Duo the RISC-V build targets is too
# small to run an ND-500 next to the ND-100.
# ND-500 support on RISC-V is not supported for now; -DND100X_ENABLE_ND500=ON
# turns it on for a larger RISC-V machine, at the user's own risk.
if(PLATFORM_RISCV OR BUILD_RISCV)
    set(ND100X_ENABLE_ND500_DEFAULT OFF)
else()
    set(ND100X_ENABLE_ND500_DEFAULT ON)
endif()
option(ND100X_ENABLE_ND500 "Build the ND-500 into nd100x when an nd500x checkout is found"
    ${ND100X_ENABLE_ND500_DEFAULT})

set(ND100X_WITH_ND500 OFF)
if(NOT ND100X_ENABLE_ND500)
    message(STATUS "ND-500 not built (ND100X_ENABLE_ND500=OFF)")
elseif(ND100X_ND500X_DIR AND EXISTS "${ND100X_ND500X_DIR}/CMakeLists.txt")
    set(ND100X_WITH_ND500 ON)
    # nd500x's libraries are all nd500_-prefixed, so nothing collides with
    # ndlib/cpu/machine/devices/debugger here.
    # nd500x's MON glue and run-one-program libraries (nd500_mon, nd500_run) are built
    # when nd100x has ndmonlib: the parent's mon target (sintranx) or nd100x's own
    # external/ndmonlib, added above so that nd500x finds TARGET mon and uses that one
    # ndmonlib (one SINTRAN state in the process). sintranx runs :DOM programs through
    # them. Without ndmonlib (Windows and RISC-V release builds, WASM) nd500x is the
    # nd500_cpu + nd500_machine configuration with no ndmonlib, which still boots NDIX
    # (NDIX needs only MON 600, served by nd500_fecall.c).
    set(ND500X_WITH_NDMON ${ND100X_WITH_NDMON} CACHE BOOL "" FORCE)
    set(ND500X_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    # Both repositories vendor external/libdap, and two add_subdirectory()'d
    # trees creating the same target is a hard CMake error. nd100x's copy is
    # the one that stays; nd500x does not need it here, since DAP belongs to
    # its debugger and that is off in the WITH_NDMON=OFF configuration above.
    set(SKIP_LIBDAP ON CACHE BOOL "" FORCE)
    add_subdirectory(${ND100X_ND500X_DIR} ${ND100X_BINARY_DIR}/nd500x EXCLUDE_FROM_ALL)

    # The MFbus bridge, src/machine/mfbus_bridge.c, joins the shared ND-5000
    # memory pool to the ND-100 bank table. It compiles to NOTHING without this
    # definition, so a machine built with no ND-500 needs none of nd500x's
    # headers.
    #
    # Applied HERE and not in src/machine/CMakeLists.txt: that directory is
    # added further up this file, before nd500x is detected, so a test of
    # ND100X_WITH_ND500 there is always false and never says so.
    target_compile_definitions(machine PRIVATE ND100X_WITH_ND500=1)
    # THE OCTOBUS CARD NEEDS IT TOO, and it is in the devices library, not this
    # one. src/devices/octobus/device_octobus.c calls
    # mfbus_service_nd5000_mailboxes() from its tick - the mailbox poll that keeps
    # the ND-500/5000 monitor from timing out after ENKICK - and that call is
    # guarded by this definition. Without the line below the guard is silently
    # false in the devices library, the poll is compiled out, and the machine times
    # out exactly as if the poll had never been written. Same trap the comment
    # above describes, one library along.
    target_compile_definitions(devices PRIVATE ND100X_WITH_ND500=1)
    target_link_libraries(devices PRIVATE nd500::ndbus nd500::headers)
    # mfbus_bridge.c creates a real Nd500Machine per ND-5000 station, so the
    # ND-500 CPU comes along. nd500x's libraries are all nd500_-prefixed, so
    # nothing collides with nd100x's own cpu/machine/ndlib.
    target_link_libraries(machine PUBLIC nd500::ndbus nd500::machine nd500::cpu)
    # nd500::headers puts nd500x's src/ on the include path so mfbus_bridge.c can
    # say "cpu/cpu_protos.h" and reach nd500x's, not nd100x's file of the same
    # basename.
    target_link_libraries(machine PRIVATE nd500::headers)
    # machine_config_apply.c builds the MFbus, the octobus card and the ND-5000
    # stations from the .ini, and is in the same library.
    message(STATUS "ND-500 ENABLED from ${ND100X_ND500X_DIR}")
    if(ND100X_ND500X_DIR STREQUAL "${CMAKE_CURRENT_LIST_DIR}/external/nd500x")
        message(STATUS "  (the external/nd500x submodule, at its pinned commit)")
    endif()
else()
    message(STATUS "ND-500 not built (no checkout at ${ND100X_ND500X_DIR})"
                   " - run 'git submodule update --init external/nd500x',"
                   " or set ND100X_ND500X_DIR to a checkout")
endif()

# ---- Ethernet controller (68000 CPU on the card, emulated by Musashi) ----
# RISC-V: OFF by default, like the ND-500; -DND100X_ENABLE_ETHERNET=ON turns
# it on. The Musashi opcode tables are pre-generated (cmake/musashi.cmake).
if(PLATFORM_RISCV OR BUILD_RISCV)
    set(ND100X_ENABLE_ETHERNET_DEFAULT OFF)
else()
    set(ND100X_ENABLE_ETHERNET_DEFAULT ON)
endif()
option(ND100X_ENABLE_ETHERNET "Build the ethernet controller (and the Musashi 68k core) into nd100x"
    ${ND100X_ENABLE_ETHERNET_DEFAULT})

if(ND100X_ENABLE_ETHERNET)
    set(MUSASHI_CONFIG_HEADER ${CMAKE_CURRENT_LIST_DIR}/src/devices/ethernet/m68k/eth_m68kconf.h)
    include(${CMAKE_CURRENT_LIST_DIR}/cmake/musashi.cmake)
    # The card lives in the devices library (src/devices/ethernet); its
    # functions are declared in its own headers, not in devices_protos.h.
    target_sources(devices PRIVATE
        ${CMAKE_CURRENT_LIST_DIR}/src/devices/ethernet/device_ethernet.c
        ${CMAKE_CURRENT_LIST_DIR}/src/devices/ethernet/eth_memory.c
        ${CMAKE_CURRENT_LIST_DIR}/src/devices/ethernet/eth_iospace.c
        ${CMAKE_CURRENT_LIST_DIR}/src/devices/ethernet/eth_lance.c
        ${CMAKE_CURRENT_LIST_DIR}/src/devices/ethernet/eth_mfp.c
        ${CMAKE_CURRENT_LIST_DIR}/src/devices/ethernet/eth_mfp_regs.c
        ${CMAKE_CURRENT_LIST_DIR}/src/devices/ethernet/eth_mfp_timer.c
        ${CMAKE_CURRENT_LIST_DIR}/src/devices/ethernet/eth_mfp_usart.c
        ${CMAKE_CURRENT_LIST_DIR}/src/devices/ethernet/eth_irq.c
        ${CMAKE_CURRENT_LIST_DIR}/src/devices/ethernet/eth_m68k.c
        ${CMAKE_CURRENT_LIST_DIR}/src/devices/ethernet/net/eth_ipcsum.c
        ${CMAKE_CURRENT_LIST_DIR}/src/devices/ethernet/net/eth_net.c
        ${CMAKE_CURRENT_LIST_DIR}/src/devices/ethernet/net/eth_pcap.c)
    target_include_directories(devices PRIVATE ${CMAKE_CURRENT_LIST_DIR}/src/devices/ethernet)
    target_compile_definitions(devices PRIVATE ND100X_WITH_ETHERNET=1)
    target_link_libraries(devices PUBLIC musashi)
    message(STATUS "Ethernet ENABLED (Musashi from external/Musashi)")
else()
    message(STATUS "Ethernet not built (ND100X_ENABLE_ETHERNET=OFF)")
endif()

# The MON glue and the run-one-program call (src/ndmon): libraries, for the shell and sintranx.
if(NOT BUILD_WASM)
    add_subdirectory(src/ndmon)
endif()

# Add frontend subdirectories conditionally
# Not when only the libraries are built (ND100X_LIBRARIES_ONLY, a parent project's build).
if(ND100X_LIBRARIES_ONLY)
    message(STATUS "nd100x: libraries only (ND100X_LIBRARIES_ONLY): no front end, no tests")
elseif(BUILD_WASM)
    add_subdirectory(src/frontend/nd100wasm)
else()
    add_subdirectory(src/frontend/nd100x)
endif()

# Add test subdirectory for every NATIVE build (Windows included).
#
# Windows used to be excluded wholesale because the printer tests use POSIX
# mkdtemp, which has no MinGW equivalent without further work. That also hid
# the CPU tests from the only platform most of this is developed on, so the
# per-test guard now lives in tests/CMakeLists.txt instead: only test_printer
# is skipped on Windows, everything else (test_hdlc, test_bcd) builds and runs.
if(NOT (BUILD_WASM OR BUILD_RISCV OR ND100X_LIBRARIES_ONLY))
    enable_testing()
    add_subdirectory(tests)
endif()

# Emscripten-specific settings are applied in src/frontend/nd100wasm/CMakeLists.txt
# Do NOT override LINK_FLAGS here - the subdirectory sets EXPORTED_FUNCTIONS etc.

# Display helper messages
if(PLATFORM_WASM OR BUILD_WASM)
    message(STATUS "")
    message(STATUS "======================= WebAssembly Build Notes =======================")
    message(STATUS "To test in a browser, serve the build directory via HTTP server:")
    message(STATUS "    cd ${ND100X_BINARY_DIR}")
    message(STATUS "    python3 -m http.server")
    message(STATUS "Then open http://localhost:8000 in your browser.")
    message(STATUS "====================================================================")
    message(STATUS "")
endif()

# Display RISC-V specific instructions
if(BUILD_RISCV)
    message(STATUS "")
    message(STATUS "======================= RISC-V Build Notes ==========================")
    message(STATUS "Building for RISC-V Linux using gcc-riscv64-unknown-linux-musl")
    message(STATUS "To build the RISC-V target:")
    message(STATUS "    mkdir -p build_riscv && cd build_riscv")
    message(STATUS "    cmake -DBUILD_RISCV=ON ..")
    message(STATUS "    make")
    message(STATUS "====================================================================")
    message(STATUS "")
endif()

# Display build configuration
message(STATUS "")
message(STATUS "======================= Build Configuration Notes =====================")
message(STATUS "Debugger support: ${DEBUGGER_ENABLED}")
if(DEBUGGER_ENABLED)
    message(STATUS "- WITH_DEBUGGER flag is set for CPU and debugger modules")
endif()
message(STATUS "====================================================================")
message(STATUS "") 